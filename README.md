<p align="center">
  <img src="data/icons/logo.svg" width="72" height="72" alt="">
</p>

<h1 align="center">Smooth Media Source</h1>

<p align="center">
  An OBS source for remote SRT, RTMP and RIST feeds.<br>
  IRL streams, remote cameras and guest feeds stay smooth and in sync, even when the connection isn't.
</p>

<p align="center">
  <a href="https://github.com/sniffingpickles/obs-smooth-media/releases/latest"><img src="https://img.shields.io/github/v/release/sniffingpickles/obs-smooth-media?label=release&color=14946d" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/OBS-32%20%7C%2033-14946d?logo=obsstudio&logoColor=white" alt="OBS 32 and 33">
  <img src="https://img.shields.io/badge/Windows-x64-14946d" alt="Windows x64">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/sniffingpickles/obs-smooth-media?color=14946d" alt="License"></a>
</p>

<p align="center">
  <a href="https://github.com/sniffingpickles/obs-smooth-media/releases/latest"><b>Download the installer</b></a>
  &nbsp;&middot;&nbsp;
  <a href="#set-up-a-source">Set up a source</a>
  &nbsp;&middot;&nbsp;
  <a href="https://discord.gg/IRLtools">Discord</a>
</p>

<p align="center">
  <img src="docs/images/properties.png" width="600" alt="Smooth Media Source properties in OBS 33, playing a live SRT feed with color bars, with its stream health and connection settings">
</p>

## Why use it

A regular Media Source stutters, drifts out of sync or needs a restart after a
rough patch on the network. Smooth Media Source rides it out:

- **Lip sync stays locked.** Audio is the master clock and every video frame
  lands on the canvas frame its timestamp belongs to. Heavy loss can cost
  pictures, but audio and video stay on one timeline.
- **The buffer adapts.** It measures how late packets arrive and keeps just
  enough delay in hand. It grows when the network gets rough and shrinks again
  once things calm down.
- **Latency comes back on its own.** After a lag spike, playback runs up to 5%
  faster with the pitch kept until the extra delay is gone. After a long stall
  it skips straight to live.
- **Dropouts are clean.** Short gaps are bridged, longer ones fade out and in
  instead of clicking, the last picture stays on screen and lost connections
  reopen at once.
- **Sender restarts play through.** A new encoder session, timestamp resets,
  resolution or frame-rate changes and new stream IDs need no manual restart.

<details>
<summary>How it handles a bad connection, in detail</summary>

**Sync.** Audio is the master clock and every video frame is shown on the
canvas frame its timestamp belongs to. Damaged timestamps, burst loss and
overloaded links can cost pictures, but audio and video stay on one timeline.

**Buffer.** It measures how late packets arrive and keeps just enough delay to
ride that out. It grows when the network gets rough and shrinks again after
about 20 seconds of calm. When the link keeps freezing and then dumping
everything at once (repeated lag spikes), it also keeps the backlog from one
spike to ride out the next, up to the maximum buffer. After a minute without
spikes it lets the extra buffer go gradually, by catching up, never by
skipping a stream that is playing fine.

**Catching up.** After a lag spike, playback runs up to 5% faster until the
extra delay is gone, with the audio time-stretched so its pitch does not
change. Right after a stall it waits a few seconds first, so it does not give
back the buffer the stall just rebuilt while the network is still rough. After
a long stall it skips straight to live instead of replaying old footage.

**Dropouts.** Lost or late audio is bridged by continuing the last waveform,
and the real audio crossfades back in when it arrives. Longer gaps fade out
and in instead of clicking, the last picture stays on screen, and lost
connections reopen immediately.

**Sender restarts.** A new encoder session, timestamp resets, resolution or
frame-rate changes and new stream IDs all play through without a manual
restart.

</details>

## Install

You need 64-bit Windows and OBS Studio 32 or newer, OBS 33 included.

1. Download `obs-smooth-media-windows-x64-setup.exe` from the
   [latest release](https://github.com/sniffingpickles/obs-smooth-media/releases/latest).
2. Close OBS and run the installer. It finds OBS on its own, a Steam copy
   included, and waits for you if OBS is still open.
3. Start OBS and add a **Smooth Media Source**.

The installer is not code-signed yet, so Windows may show a SmartScreen
warning. Release downloads include a SHA-256 digest for verification.

**Updates.** When a new version is out, the source's properties say so and
offer **Update now**. It downloads the installer from this repository's
releases, checks its SHA-256 digest and runs it. **Check for updates** in the
Start menu does the same. The plugin looks for a new release once, 15 seconds
after OBS starts; set the environment variable
`SMOOTH_MEDIA_NO_UPDATE_CHECK=1` to turn that off.

<details>
<summary>Where it installs, portable OBS and manual install</summary>

The plugin goes to `C:\ProgramData\obs-studio\plugins\obs-smooth-media`, the
folder OBS 33 expects and the one OBS 30 to 32 also read. OBS updates never
touch it. It carries a build for each FFmpeg that OBS 32 and 33 use and picks
the right one when OBS starts, so it keeps working when an OBS update moves to
a newer FFmpeg. Copies an older installer put in the OBS folder are removed,
so OBS doesn't load two.

**Portable OBS.** Choose its folder in the installer and the plugin goes into
that OBS folder instead.

**Manual install.** Unzip `obs-smooth-media-<version>-windows-x64.zip` into
`C:\ProgramData\obs-studio\plugins\` (for a portable OBS 33, into its
`plugins` folder) so that you get `...\plugins\obs-smooth-media\`.

</details>

## Set up a source

Add a **Smooth Media Source**, paste the playback URL from your server and
press **OK**.

```text
srt://server:9000?mode=caller
rtmp://server:1935/app/stream
rist://server:9001
```

### The URL check

The properties check the URL as you type. They say what kind of stream it is
and catch common mistakes, such as an RTMP URL without a stream name, an SRT
passphrase of the wrong length or SRT latency given in milliseconds instead of
microseconds. The hint never repeats the URL itself.

<img src="docs/images/url-check.png" alt="A source that can't reach its stream: a red status, the last error, and a warning that the RTMP URL has no stream name">

### Stream health

The card at the top shows whether the feed is live, its codec, resolution and
bit rate, the current delay against the target, and how many reconnects,
freezes and skips the session has had. **Refresh** updates it and
**Reconnect now** reopens the stream.

<img src="docs/images/stream-health.png" alt="Stream health for a live H.264 feed on a rough connection: 327 ms of delay against a 300 ms target, 150 ms of jitter and no freezes">

### Latency profiles

Pick the profile that matches the connection:

| Profile | Delay kept in hand | For |
|---|---|---|
| Low latency | 80 ms, grows up to 1 s | Strong, steady connections: wired, good Wi-Fi or 5G |
| Balanced (default) | 150 ms, grows up to 2 s | Most IRL streams |
| Rock solid | 0.5 s, grows up to 5 s | Weak cellular and long lag spikes; fewer freezes, more delay |
| Custom | your values | You set each value yourself |

<img src="docs/images/profiles.png" alt="The Latency section with the four profiles and the description of Balanced">

Sources set up before profiles existed keep their values: those whose latency
settings were changed open as **Custom**, the rest as **Balanced**, which has
the same values as the old defaults.

<details>
<summary>All settings</summary>

| Setting | Default | What it does |
|---|---|---|
| Stream URL | | The playback URL for the feed |
| Reconnect after no data for | 5 s | Drops and reopens a connection that has gone silent |
| Profile | Balanced | Sets the latency settings below; choose Custom to set them yourself |
| Minimum buffer | 150 ms | The smallest delay kept in hand; the adaptive buffer never goes below it |
| Adaptive buffering | on | Grows the buffer to cover measured network jitter and repeated lag spikes |
| Maximum adaptive buffer | 2000 ms | Upper limit for the adaptive buffer; raise it for links whose spikes last longer |
| Catch-up speed | 5 % | How much faster playback may run to win back latency; 0 keeps audio at original speed. When the buffer must grow, playback slows by up to 5 % with pitch kept, 3 % without |
| Keep pitch while changing speed | on | Speed changes time-stretch the audio so voices and music keep their pitch |
| Skip to live when behind by | 1000 ms | Skips ahead instead of speeding up when this far behind; 0 never skips |
| Hardware decoding | off | Decodes on the GPU, falling back to software if it fails |
| Hide damaged frames | off | Holds the last clean picture instead of showing frames damaged by packet loss (always on for HEVC) |
| Clear picture after no data for | 0 s | Blanks the source after a long outage; 0 keeps the last picture |
| Audio only | off | Plays the audio and ignores the video |
| Input format | | Forces a container such as `mpegts`; leave blank unless needed |
| FFmpeg options | | Extra demuxer or protocol options for unusual feeds |
| Disconnect when not visible | off | Closes the connection while the source is not shown |
| Verbose logging | off | Logs a status line every second instead of every 10 seconds |

Minimum buffer through Skip to live show only for the Custom profile. Input
format, FFmpeg options, Disconnect when not visible and Verbose logging are
under **Show advanced options**, which stays open while any of them is in use.

</details>

<details>
<summary>Protocols and codecs</summary>

RTMP, SRT and RIST support depends on the FFmpeg build loaded by OBS. The
plugin lists the available protocols in the OBS log when it starts.

Enhanced RTMP feeds automatically advertise AV1, HEVC and VP9 support to
compatible servers such as MediaMTX. H.264 and HEVC work over both SRT and
RTMP. Send AV1 over RTMP: FFmpeg cannot read AV1 from the MPEG-TS that SRT
carries, so over SRT the picture stays blank (the log says so).

OBS's FFmpeg decodes AV1 in software with libaom. On a 4-core i7-7700 libaom
decoded 1080p60 at 8 Mbps at about 165 frames a second, so software decoding
keeps up; hardware decoding takes that load off the CPU on a GPU that decodes
AV1. On a GPU that cannot, the source switches to software at once and
remembers it; the picture starts at the next keyframe.

</details>

<details>
<summary>Logs and scripting</summary>

The status line in the OBS log shows the current latency, buffer target,
measured jitter and spike level, playback speed, stalls, skips and decoder
statistics. Scripts get the same numbers through the obs-websocket vendor
request `GetStatus` (vendor `obs-smooth-media`, request data
`{"sourceName": "..."}`).

</details>

## If something goes wrong

1. Turn on **Verbose logging** under **Show advanced options**.
2. Reproduce the problem for a minute.
3. In OBS, choose **Help → Log Files → Upload Current Log File**.
4. Open an issue in the
   [issue tracker](https://github.com/sniffingpickles/obs-smooth-media/issues)
   with the log link, the kind of feed, whether hardware decoding was on and
   what you saw or heard.

Stream URLs can contain private keys or tokens, so check before you paste one.

If a source's properties say **Smooth Media Source can't start**, the plugin's
files are incomplete or this OBS uses an FFmpeg newer than the plugin knows.
Your sources keep their settings: click **Update Smooth Media Source** and
restart OBS.

On OBS 33, a warning about OBS's old plugin folder comes with a **Fix install
location** button that reinstalls into the folder OBS expects.

<details>
<summary>Building from source</summary>

Install Visual Studio 2022 with the C++ desktop workload and CMake 3.16 or
newer. The setup script downloads the OBS 32.2.2 runtime, source headers and
dependency SDK used by the current Windows build.

```powershell
git clone https://github.com/sniffingpickles/obs-smooth-media.git
cd obs-smooth-media
.\setup-windows-deps.ps1
.\build-windows.bat "deps\obs-studio" "deps\obs-deps"
```

The build writes the ready plugin folder to `build_win\plugin\obs-smooth-media`:
the FFmpeg-free loader `obs-smooth-media.dll` that OBS loads (again in
`bin\64bit` for OBS 30 to 32), and in `data\bin` the plugin built for this
OBS's FFmpeg, `obs-smooth-media-ffmpeg62.dll`. Copy the folder into
`C:\ProgramData\obs-studio\plugins\`. Release builds also compile the FFmpeg
61 build used by OBS 32.0 and 32.1 and put both in one folder.

</details>

## Community

- [IRLtools Discord](https://discord.gg/IRLtools)
- [IRLhosting.com](https://irlhosting.com)

## License

GNU General Public License v2.0. See [LICENSE](LICENSE).
