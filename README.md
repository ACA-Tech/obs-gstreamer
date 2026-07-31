GStreamer OBS Studio plugin
===

1. An OBS Studio source plugin to feed GStreamer launch pipelines into [OBS
Studio].

This plugin has interesting use cases but may be difficult to understand and is
clunky use if you are _not_ familiar with GStreamer.

This may be interesting for people trying to run OBS Studio to different platforms like the RaspberryPi or NVIDIA Tegra.

2. An OBS Studio video filter plugin to use GStreamer pipelines as video filters in [OBS Studio].

This may be handy to quickly get some simple filters in but also complex pipelines are possible as long as no rate or dimension changes are done.

3. An OBS Studio audio filter plugin to use GStreamer pipelines as audio filters in [OBS Studio].

This may be handy to quickly get some simple filters in but also complex pipelines are possible as long as no rate or dimension changes are done.

Prebuilt
---

### Windows

The experimental 64-bit Windows package contains two matching files:

- `obs-gstreamer.dll`
- `obs-gstreamer-core.bin`

Copy both files from the same package into OBS's `obs-plugins/64bit`
directory. Install or copy the complete official **MinGW 64-bit GStreamer
runtime**. Adding GStreamer to `PATH` is not required.

To select the runtime:

1. Start OBS.
2. Open **Tools > OBS-gstreamer settings**.
3. Review the selected location, detected release, and required-component
   inventory.
4. If needed, choose **Browse...** and select the GStreamer installation
   folder.
5. Choose **Save and Close**. Restart OBS if the plug-in reports that the
   effective location changed.

The recommended selection is the runtime root that directly contains `bin`,
`lib`, and `libexec`, for example
`C:\AEN_OBS_portable\gstreamer\1.0\mingw_x86_64`. The selector also accepts
that runtime's `bin` folder or the outer `gstreamer` folder and normalizes it to
the runtime root. It checks only these standard layouts; it does not recurse
through arbitrary subfolders.

The settings window verifies every required DLL, the GStreamer plug-in
directory, and the 64-bit plug-in scanner. Each item is marked as found or
missing and its Windows file version is shown when embedded. Some MinGW
GStreamer files do not embed an individual version, so the window labels the
detected installer-package version as `(runtime)` instead. The setting cannot
be saved until all required components are usable. If no valid runtime is
available, the bootstrap remains loaded in configuration-only mode so the
Tools menu remains available.

Download the official **MinGW x86_64** installer from the [GStreamer Windows
download page]. During setup, choose **Only runtime**. Development headers and
debug symbols are not required, although installing them does not prevent the
plug-in from working. Keep the installed directory structure intact.

For a portable setup, keep the complete runtime tree below the OBS folder in
either of these layouts:

```text
AEN_OBS_portable\gstreamer\bin
AEN_OBS_portable\gstreamer\lib
AEN_OBS_portable\gstreamer\libexec
```

```text
AEN_OBS_portable\gstreamer\1.0\mingw_x86_64\bin
AEN_OBS_portable\gstreamer\1.0\mingw_x86_64\lib
AEN_OBS_portable\gstreamer\1.0\mingw_x86_64\libexec
```

When the selected runtime is inside the OBS folder, its path is stored relative
to the OBS root, so the complete portable folder can be moved or copied without
editing the setting. A saved selection is authoritative: if it becomes missing
or incomplete, use the Tools menu to select it again.

For scripted launches, `OBS_GSTREAMER_BIN` can override the saved selection and
may point to the runtime root or its `bin` directory. Without an override or
saved selection, the plugin also checks `<OBS folder>\gstreamer`, the official
installer environment variable and registry entries, and the conventional
`C:\gstreamer` location.

Experimental prebuilt macOS plugin available. You still require the GStreamer
run-time installed via [Macports] (not Homebrew).

Experimental prebuilt Linux plugin is available. You still require the GStreamer
run-time installed via your Linux ditribution's package manager.

Linux plugins can be installed in locations that follow this scheme:
```
~/.config/obs-studio/plugins/<pluginname>/bin/64bit/<pluginname>.so
```

For Flatpak use:
```
flatpak install com.obsproject.Studio.Plugin.Gstreamer
```

[OBS Studio]: https://obsproject.com/
[GStreamer run-time]: https://gstreamer.freedesktop.org/download/#windows
[GStreamer Windows download page]: https://gstreamer.freedesktop.org/download/#windows
[Macports]: https://www.macports.org/

Usage
---

The source plugin makes use of the GStreamer launch pipeline descriptions. Please
refer to the GStreamer documentation to understand what this means:

https://gstreamer.freedesktop.org/documentation/tools/gst-launch.html

This plugins provides two media sinks named `video` and `audio`. These are the
media sinks that hand over data to OBS Studio. So your pipeline should connect
to these sinks.

An example pipeline:

    videotestsrc is-live=true ! video/x-raw, framerate=30/1, width=960, height=540 ! video. audiotestsrc wave=ticks is-live=true ! audio/x-raw, channels=2, rate=44100 ! audio.

RTMP example:

    uridecodebin uri=rtmp://wowzaec2demo.streamlock.net/vod/mp4:bigbuckbunny_1500.mp4 name=bin ! queue ! video. bin. ! queue ! audio.

RTSP example:

    uridecodebin uri=rtsp://wowzaec2demo.streamlock.net/vod/mp4:BigBuckBunny_115k.mov name=bin ! queue ! video. bin. ! queue ! audio.

RTSP example with h265 decoding via Nvidia GPU and MP2L2 audio extraction:

    rtspsrc location=rtspt://admin:*****@*****.ath.cx:555/Streaming/Channels/101 name=bin ! queue ! rtph265depay ! nvdec ! gldownload ! watchdog timeout=10000 ! video. bin. ! queue ! rtpmpadepay ! mpegaudioparse ! mpg123audiodec ! audio.

RTSP H264 TS source with NTP sync and Nvidia GPU decoder example:

    rtspsrc location=rtsp://h264-encoder.local/main1 rfc7273-sync=true buffer-mode=4 latency=40 ! rtmp2tdepay ! tsdemux latency=0 ! h264parse ! nvh264dec ! video.

HLS example:

    uridecodebin uri=http://wowzaec2demo.streamlock.net:1935/vod/mp4:sample.mp4/playlist.m3u8 name=bin ! queue ! video. bin. ! queue ! audio.

Linux webcam example:

    v4l2src ! decodebin ! video.

Linux webcam example with watchdog (automatically restarts the pipeline if the webcam stream crashes for some reason):

    v4l2src ! watchdog ! decodebin ! video.



If you don't understand what is happening in these lines please check the
GStreamer documentation as mentioned above!


Build
---

```shell
$ meson --buildtype=release build
$ ninja -C build

# optional for installing the plugin
$ sudo ninja -C build install
```

By default it will install in the plugin directory of the user's home directory. (Linux only!)

For system wide installs or other platforms you will need to pass additional options for the install location.

E.g.
```shell
meson setup build --buildtype=release --prefix=/usr --libdir=lib/obs-plugins
```
will install at `/usr/lib/obs-plugins`.
