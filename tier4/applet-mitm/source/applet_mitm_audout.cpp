#include "applet_mitm_audout.hpp"
#include "audout_buffer.hpp"
#include "audout_frames.hpp"
#include "audout_policy.hpp"
#include "applet_mitm_audio.hpp"
#include "applet_mitm_dmdbg.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_sm.hpp"
#include "applet_mitm_nv.hpp"

namespace ams::mitm::applet {

    namespace {

        /* see applet_mitm_am.cpp: forwarded objects close with the wrapper,
         * and an out-object on a non-domain session gets its forward service
         * through the tier4 libstratosphere side channel */
        std::shared_ptr<::Service> MakeForward(const ::Service &s) {
            return std::shared_ptr<::Service>(new ::Service(s), [](::Service *p) { serviceClose(p); delete p; });
        }

        void PendForward(const std::shared_ptr<::Service> &fwd) {
            if (!serviceIsDomain(fwd.get()) && !serviceIsDomainSubservice(fwd.get())) {
                ::ams::sf::impl::g_tier4_pending_mitm_forward = fwd;
            }
        }

        enum PortIndex {
            PortIndex_AudOut,
            PortIndex_Count,
        };

        constexpr sm::ServiceName AudOutServiceName = sm::ServiceName::Encode("audout:u");

        struct AudOutServerOptions {
            static constexpr size_t PointerBufferSize   = 0x1000;
            static constexpr size_t MaxDomains          = 0;
            static constexpr size_t MaxDomainObjects    = 0;
            static constexpr bool CanDeferInvokeRequest = false;
            static constexpr bool CanManageMitmServers  = true;
        };
        /* a game's audout:u session and the IAudioOut sessions it opens */
        constexpr size_t AudOutMaxSessions = 8;

        class AudOutServerManager final : public sf::hipc::ServerManager<PortIndex_Count, AudOutServerOptions, AudOutMaxSessions> {
            private:
                virtual Result OnNeedsToAccept(int port_index, Server *server) override;
        };

        AudOutServerManager g_audout_server_manager;

        alignas(os::ThreadStackAlignment) constinit u8 g_audout_stack[8_KB];
        constinit os::ThreadType g_audout_thread;
        void AudOutLoopThread(void *) { LoopProcessSafely(g_audout_server_manager, "audout"); }

        Result AudOutServerManager::OnNeedsToAccept(int port_index, Server *server) {
            std::shared_ptr<::Service> fsrv;
            sm::MitmProcessInfo client_info;
            server->AcknowledgeMitmSession(std::addressof(fsrv), std::addressof(client_info));
            AMS_ABORT_UNLESS(port_index == PortIndex_AudOut);
            LogLine("audout: program %016llx's audout:u wrapped", static_cast<unsigned long long>(client_info.program_id.value));
            R_RETURN(this->AcceptMitmImpl(server, sf::CreateSharedObjectEmplaced<IAudOutMgrMitm, AudOutMgrMitm>(decltype(fsrv)(fsrv), client_info), fsrv));
        }

        /* libnx's AudioOutBuffer, nn::audio::AudioOutBuffer */
        using AudOutBuffer = sft::audout::Buffer;

        /* one buffer is read at a time (one server thread) */
        alignas(0x1000) constinit u8 g_audout_scratch[0x1000];

        // NS needs the complete NACP+icon buffer (144 KiB), not just the NACP.
        // Keep it out of the 8-KiB server stack and the 96-KiB general heap.
        // Serialized, metadata-only; no per-frame allocation or icon processing.
        alignas(0x1000) constinit ::NsApplicationControlData g_control_data{};
        static_assert(offsetof(::NacpStruct, video_capture)==0x3035);
        constinit os::SdkMutex g_recording_lock;
        sft::audout::RecordingCache g_recording_cache;
        constinit ::Service g_control_service{};
        bool g_control_available=false; // initialized before RegisterMitmServer

        void InitRecordingMetadata() {
            // Acquire the read-only session before registering the query hook:
            // ShouldMitm never opens an SM connection or another NS interface.
            ::Result rc;
            {
                SmUse sm;
                rc=::nsInitialize();
            }
            if (R_FAILED(rc)) {
                LogLine("audout: NACP service unavailable rc=0x%x - retaining viewer gate",rc);
                return;
            }
            rc=::nsGetReadOnlyApplicationControlDataInterface(&g_control_service);
            ::nsExit();
            g_control_available=R_SUCCEEDED(rc);
            if (!g_control_available) {
                LogLine("audout: read-only NACP interface unavailable rc=0x%x - retaining viewer gate",rc);
            }
        }

        sft::audout::Recording RecordingFor(const sm::MitmProcessInfo &client) {
            std::scoped_lock lk(g_recording_lock);
            return g_recording_cache.Get(client.process_id.value,client.program_id.value,[&] {
                if (!g_control_available) { return sft::audout::Recording::Unknown; }
                std::memset(&g_control_data,0,sizeof(g_control_data));
                const struct { u8 source; u8 pad[7]; u64 title; } in =
                    {NsApplicationControlSource_Storage,{},client.program_id.value};
                u32 size=0;
                const ::Result rc=serviceDispatchInOut(&g_control_service,0,in,size,
                    .buffer_attrs={SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                    .buffers={{&g_control_data,sizeof(g_control_data)}},
                );
                auto policy=sft::audout::Recording::Unknown;
                if (R_SUCCEEDED(rc) && size<=sizeof(g_control_data)) {
                    policy=sft::audout::RecordingFromNacp(reinterpret_cast<const u8 *>(&g_control_data),size);
                }
                LogLine("audout: NACP %016llx pid %llu rc=0x%x bytes=%u policy=%u (0 unknown, 1 disabled, 2 enabled)",
                    static_cast<unsigned long long>(client.program_id.value),
                    static_cast<unsigned long long>(client.process_id.value),rc,size,static_cast<unsigned>(policy));
                return policy;
            });
        }

    }

    /* Preserve the upstream viewer gate for recordable/unknown retail games.
     * Only NACP VideoCapture=Disabled permits pre-viewer interception: an
     * existing forwarded audout manager cannot be wrapped on late attach.
     * PCM reads remain gated separately by AudioOutWanted(). */
    bool AudOutMgrMitm::ShouldMitm(const sm::MitmProcessInfo &client_info) {
        const u32 state=g_live_state.load(std::memory_order_relaxed);
        return sft::audout::ShouldProxy(ncm::IsApplicationId(client_info.program_id),
            g_audio_enabled.load(std::memory_order_relaxed),client_info.override_status.IsHbl(),
            state==LiveState_WaitGame || state==LiveState_Streaming,
            g_stream_enabled.load(std::memory_order_relaxed),[&] {return RecordingFor(client_info);});
    }

    Result AudOutMgrMitm::Open(u32 cmd, sf::Out<AudOutInfo> &out_info, sf::Out<sf::SharedPointer<IAudOutObjMitm>> &out, const void *name_in, size_t name_in_size, void *name_out, size_t name_out_size, const AudOutParam &param, u64 aruid, sf::CopyHandle &process) {
        const struct { AudOutParam param; u64 aruid; } in = { param, aruid };
        const u32 attr = cmd == 1 ? SfBufferAttr_HipcMapAlias : SfBufferAttr_HipcAutoSelect;
        AudOutInfo info = {};
        ::Service obj = {};
        R_TRY(serviceMitmDispatchInOut(m_forward_service.get(), cmd, in, info,
            .buffer_attrs    = { attr | SfBufferAttr_In, attr | SfBufferAttr_Out },
            .buffers         = { { name_in, name_in_size }, { name_out, name_out_size } },
            .in_send_pid     = true,
            .in_num_handles  = 1,
            .in_handles      = { process.GetOsHandle() },
            .out_num_objects = 1,
            .out_objects     = std::addressof(obj),
            .override_pid    = m_client_info.process_id.value,
        ));
        out_info.SetValue(info);
        LogLine("audout: program %016llx opened an audio out - %u Hz, %u channels, format %u", static_cast<unsigned long long>(m_client_info.program_id.value),
                info.sample_rate, info.channel_count, info.sample_format);
        const sf::cmif::DomainObjectId target{serviceGetObjectId(std::addressof(obj))};
        auto fwd = MakeForward(obj);
        PendForward(fwd);
        out.SetValue(sf::CreateSharedObjectEmplaced<IAudOutObjMitm, AudOutObjMitm>(decltype(fwd)(fwd), m_client_info, info.channel_count), target);
        R_SUCCEED();
    }

    Result AudOutMgrMitm::OpenAudioOut(sf::Out<AudOutInfo> out_info, sf::Out<sf::SharedPointer<IAudOutObjMitm>> out, const sf::InBuffer &name_in, const sf::OutBuffer &name_out, AudOutParam param, const sf::ClientAppletResourceUserId &aruid, sf::CopyHandle &&process) {
        R_RETURN(this->Open(1, out_info, out, name_in.GetPointer(), name_in.GetSize(), name_out.GetPointer(), name_out.GetSize(), param, aruid.GetValue().value, process));
    }

    Result AudOutMgrMitm::OpenAudioOutAuto(sf::Out<AudOutInfo> out_info, sf::Out<sf::SharedPointer<IAudOutObjMitm>> out, const sf::InAutoSelectBuffer &name_in, const sf::OutAutoSelectBuffer &name_out, AudOutParam param, const sf::ClientAppletResourceUserId &aruid, sf::CopyHandle &&process) {
        R_RETURN(this->Open(3, out_info, out, name_in.GetPointer(), name_in.GetSize(), name_out.GetPointer(), name_out.GetSize(), param, aruid.GetValue().value, process));
    }

    void AudOutObjMitm::Take(const void *buf, size_t size) {
        if (size < sizeof(AudOutBuffer) || !AudioOutWanted()) { return; }
        AudOutBuffer b;
        std::memcpy(std::addressof(b), buf, sizeof(b));
        if (!sft::audout::ValidSamples(b)) { return; }
        /* read through the stream's debug handle on this very game, if it holds one */
        std::scoped_lock lk(g_app_dbg_lock);
        const u32 dbg = g_app_dbg.load(std::memory_order_acquire);
        if (dbg == 0 || g_app_dbg_pid.load(std::memory_order_relaxed) != m_client_info.process_id.value) { return; }
        AudioOutBegin(m_audio_cursor,m_audio_generation,static_cast<size_t>(b.data_size/(m_channels*2)*4));
        const u64 src = b.buffer; // next/data_offset are unused by audout
        /* Each AudioOutFeed begins at channel zero. Never split an s16
         * interleaved frame: six channels require 4092-byte, not 4096-byte,
         * chunks. An incomplete trailing frame is not submitted. */
        for (u64 off = 0; off < b.data_size; ) {
            const size_t n = sft::audout::ReadBytes(static_cast<size_t>(b.data_size-off),sizeof(g_audout_scratch),m_channels);
            if(n==0)break;
            if (!DbgRead(static_cast<svc::Handle>(dbg), g_audout_scratch, src + off, n)) { return; }
            AudioOutFeed(g_audout_scratch, n, m_channels,m_audio_cursor);
            off += n;
        }
    }

    Result AudOutObjMitm::AppendAudioOutBuffer(const sf::InBuffer &buf, u64 tag) {
        AMS_UNUSED(tag);
        this->Take(buf.GetPointer(), buf.GetSize());
        R_THROW(sm::mitm::ResultShouldForwardToSession());
    }

    Result AudOutObjMitm::AppendAudioOutBufferAuto(const sf::InAutoSelectBuffer &buf, u64 tag) {
        AMS_UNUSED(tag);
        this->Take(buf.GetPointer(), buf.GetSize());
        R_THROW(sm::mitm::ResultShouldForwardToSession());
    }

    void StartAudOutMitm() {
        InitRecordingMetadata();
        /* the audio sysmodule's pointer buffer must fit in ours, or accepting a session aborts */
        {
            os::NativeHandle h = os::InvalidNativeHandle;
            if (const Result rc = sm::GetServiceHandle(std::addressof(h), AudOutServiceName); R_FAILED(rc)) {
                LogLine("audout: audout:u not reachable rc=0x%x - no audout sound", rc.GetValue());
                return;
            }
            ::Service s = {};
            serviceCreate(std::addressof(s), h);
            const u16 pbs = s.pointer_buffer_size;
            serviceClose(std::addressof(s));
            LogLine("audout: audout:u pointer buffer %#x (ours %#zx)", pbs, AudOutServerOptions::PointerBufferSize);
            if (pbs > AudOutServerOptions::PointerBufferSize) { LogLine("audout: pointer buffer too large - not wrapping audout:u"); return; }
        }
        if (const Result rc = g_audout_server_manager.RegisterMitmServer<AudOutMgrMitm>(PortIndex_AudOut, AudOutServiceName); R_FAILED(rc)) {
            LogLine("audout: mitm not registered rc=0x%x", rc.GetValue());
            return;
        }
        if (R_FAILED(os::CreateThread(std::addressof(g_audout_thread), AudOutLoopThread, nullptr, g_audout_stack, sizeof(g_audout_stack),
                                      ServerThreadPriority))) {
            LogLine("audout: server thread not created");
            return;
        }
        os::SetThreadNamePointer(std::addressof(g_audout_thread), "applet-mitm.AudOut");
        os::StartThread(std::addressof(g_audout_thread));
        NoteThread(std::addressof(g_audout_thread));
        LogLine("audout: audout:u wrapped - a game's own PCM is the stream's sound when nothing else has it");
    }

}
