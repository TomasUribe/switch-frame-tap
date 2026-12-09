# Switch Frame Tap - Samsung TV receiver (Tizen)

A web app for Samsung smart TVs (Tizen 3.0 and later, 2017+). It connects to the
console over the network on the WebSocket port 9952 (Tizen web apps cannot open
plain TCP), plays the picture through the TV's video decoder (Media Source
Extensions) and the sound through Web Audio.

On the Switch: Connection = network in the Switch Frame Tap app (restart once).
On the TV: type the Switch's address with the number keys (the red button or
the right arrow types a dot); it is remembered. Back quits, Info shows stats.

Build and install (Tizen Studio CLI, a Samsung certificate for the TV):

    tizen package -t wgt -s <profile> -- tizen-tv
    tizen install -n SwitchFrameTap.wgt -t <tv>

`tools/fake-console.js` serves a recorded `.sft` stream on port 9952 for
testing the app without a Switch.
