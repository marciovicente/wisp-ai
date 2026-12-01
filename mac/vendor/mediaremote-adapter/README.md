Pinned copy of https://github.com/ungive/mediaremote-adapter at commit 9e9dcbe (BSD 3-Clause, see LICENSE): only the perl script and the framework sources, no test client, nothing modified.
Why: since macOS 15.4, MediaRemote (Now Playing) answers only callers whose signing identity is com.apple.*; anything else gets nil, no error. So the bridge runs it inside /usr/bin/perl (com.apple.perl).
Built by mac/build.sh (one clang -dynamiclib call, no cmake) into Wisp.app/Contents/Resources/, next to the bridge; bridge/nowplaying.py spawns it.
