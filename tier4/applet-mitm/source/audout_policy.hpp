#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace sft::audout {
enum class Recording { Unknown, Disabled, Enabled };

inline Recording RecordingFromNacp(const std::uint8_t *data, std::size_t bytes) {
    constexpr std::size_t VideoCaptureOffset = 0x3035, NacpSize = 0x4000;
    if (!data || bytes < NacpSize) { return Recording::Unknown; }
    switch (data[VideoCaptureOffset]) {
        case 0: return Recording::Disabled;
        case 1: case 2: return Recording::Enabled;
        default: return Recording::Unknown;
    }
}

// One lookup per process/title while cached, including errors. Never run an
// NS query for each appended PCM buffer or retry every manager session.
class RecordingCache {
    struct Entry { std::uint64_t pid=0, title=0; Recording recording=Recording::Unknown; bool valid=false; };
    std::array<Entry, 8> entries{};
    std::size_t next=0;
public:
    template<class Query> Recording Get(std::uint64_t pid, std::uint64_t title, Query query) {
        for (const auto &entry:entries) {
            if (entry.valid && entry.pid==pid && entry.title==title) { return entry.recording; }
        }
        const auto recording=query();
        entries[next]={pid,title,recording,true};
        next=(next+1)%entries.size();
        return recording;
    }
};

// Preserve v0.7.20's viewer gate. The only new exception is an explicitly
// recording-disabled retail title while Stream and Game audio are enabled.
template<class Query> bool ShouldProxy(bool application, bool audio, bool homebrew,
                                      bool viewer, bool stream, Query recording) {
    if (!application || !audio) { return false; }
    if (homebrew || viewer) { return true; }
    return stream && recording()==Recording::Disabled;
}
}
