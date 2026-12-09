# Smooth Media Source

An OBS source for remote RTMP, SRT, and RIST feeds.

Use it when a normal Media Source starts sounding choppy, falls out of sync,
or needs to be restarted after a rough network patch. It was made for remote
cameras, guest feeds, and IRL streams.

What it does on a bad connection:

- **Lip sync stays locked.** Audio is the master clock and every video frame
  is shown on the canvas frame its timestamp belongs to.
- **The buffer adapts.** It measures how late packets arrive and keeps just
  enough delay to ride that out. It grows when the network gets rough and
  shrinks again after about 20 seconds of calm. When the link keeps freezing
  and then dumping everything at once (repeated lag spikes), it also keeps
  the backlog from one spike to ride out the next, up to the maximum buffer.
  After a minute without spikes it lets the extra buffer go gradually, by
  catching up, never by skipping a stream that is playing fine.
- **Latency comes back on its own.** After a lag spike, playback runs up to 5%
  faster until the extra delay is gone, with the audio time-stretched so its
  pitch does not change. Right after a stall it waits a few seconds first, so
  it does not give back the buffer the stall just rebuilt while the network
  is still rough. After a long stall it skips straight to live instead of
  replaying old footage.
- **Dropouts are clean.** Lost or late audio is bridged by continuing the last
  waveform, and the real audio crossfades back in when it arrives. Longer gaps
  fade out and in instead of clicking, the last picture stays on screen, and
  lost connections reopen immediately.
- **Heavy loss does not break sync.** Damaged timestamps, burst loss and
  overloaded links can cost pictures, but audio and video stay on one
  timeline.
- **Sender restarts are handled.** A new encoder session, timestamp resets,
  resolution or frame-rate changes and new stream IDs all play through without
  a manual restart.

## Install

You need 64-bit Windows and OBS Studio 32 or newer, OBS 33 included.

1. Download `obs-smooth-media-windows-x64-setup.exe` from
   [Releases](https://github.com/sniffingpickles/obs-smooth-media/releases).
2. Close OBS and run the installer. It finds OBS on its own, including a
   Steam copy, and waits for you if OBS is still open.
3. Open OBS and add a **Smooth Media Source**.

The plugin goes to `C:\ProgramData\obs-studio\plugins\obs-smooth-media`, the
folder OBS 33 expects and the one OBS 30 to 32 also read. OBS updates never
touch it, and the plugin keeps working when an update moves OBS to a newer
FFmpeg: it carries a build for each FFmpeg that OBS 32 and 33 use and picks
the right one when OBS starts. Copies an older installer put in the OBS
folder are removed, so OBS doesn't load two.

For a portable OBS, choose its folder in the installer; the plugin then goes
into that OBS folder instead.

**Updates.** When a new version is out, the source's properties say so and
offer **Update now**: it downloads the installer from this repository's
releases, checks its SHA-256 digest and runs it. **Check for updates** in the
Start menu does the same. The plugin looks for a new release once, 15 seconds
after OBS starts; set the environment variable `SMOOTH_MEDIA_NO_UPDATE_CHECK=1`
to turn that off.

**Manual install.** Unzip `obs-smooth-media-<version>-windows-x64.zip` into
`C:\ProgramData\obs-studio\plugins\` (for a portable OBS 33, into its
`plugins` folder) so that you get `...\plugins\obs-smooth-media\`.

The installer is not code-signed yet, so Windows may show a SmartScreen
warning. Release downloads include a SHA-256 digest for verification.

## Use it

Add a **Smooth Media Source**, paste the playback URL, and press **OK**.

```text
rtmp://server:1935/app/stream
srt://server:9000?mode=caller
rist://server:9001
```

The properties page checks the URL as you type: it tells you which kind of
stream it is and catches common mistakes, such as an RTMP URL without a
stream name, an SRT passphrase of the wrong length or SRT latency given in
milliseconds instead of microseconds. It never repeats the URL itself.

The **Stream health** card at the top shows whether the feed is live, its
codec, resolution and bit rate, the current delay against the target, and how
many reconnects, freezes and skips the session has had. Press **Refresh** to
update it, or **Reconnect now** to reopen the stream.

Pick a latency **Profile** to match the connection:

| Profile | Delay kept in hand | For |
|---|---|---|
| Low latency | 80 ms, grows up to 1 s | Strong, steady connections: wired, good Wi-Fi or 5G |
| Balanced (default) | 150 ms, grows up to 2 s | Most IRL streams |
| Rock solid | 0.5 s, grows up to 5 s | Weak cellular and long lag spikes; fewer freezes, more delay |
| Custom | your values | Each setting below set by hand |

Sources set up before profiles existed keep their values: those whose latency
settings were changed open as **Custom**, the rest as **Balanced**, which has
the same values as the old defaults.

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

The status line in the OBS log shows the current latency, buffer target,
measured jitter and spike level, playback speed, stalls, skips and decoder
statistics. The same
numbers are available to scripts through the obs-websocket vendor request
`GetStatus` (vendor `obs-smooth-media`, request data `{"sourceName": "..."}`).

RTMP, SRT, and RIST support depends on the FFmpeg build loaded by OBS. The
plugin lists the available protocols in the OBS log when it starts.
Enhanced RTMP feeds automatically advertise AV1, HEVC, and VP9 support to
compatible servers such as MediaMTX. H.264 and HEVC work over both SRT and
RTMP. Send AV1 over RTMP: FFmpeg cannot read AV1 from the MPEG-TS that SRT
carries, so over SRT the picture stays blank (the log says so). OBS's FFmpeg
decodes AV1 in software with libaom. On a 4-core i7-7700 libaom decoded
1080p60 at 8 Mbps at about 165 frames a second, so software decoding keeps
up; hardware decoding takes that load off the CPU on a GPU that decodes AV1.
On a GPU that cannot, the source switches to software at once and remembers
it; the picture starts at the next keyframe.

## If something goes wrong

Turn on **Verbose logging** (under **Show advanced options**), reproduce the
problem for a minute, then use **Help → Log Files → Upload Current Log File**
in OBS.

If a source's properties say **Smooth Media Source can't start**, the plugin's
files are incomplete or this OBS uses an FFmpeg newer than the plugin knows.
Your sources keep their settings; click **Update Smooth Media Source** and
restart OBS. On OBS 33, a warning about OBS's old plugin folder has a **Fix
install location** button that reinstalls into the folder OBS expects.

Please include:

- the uploaded log link;
- the kind of feed you used;
- whether hardware decoding was enabled; and
- what you saw or heard.

Bug reports belong in the
[issue tracker](https://github.com/sniffingpickles/obs-smooth-media/issues).
Remember that stream URLs can contain private keys or tokens.

<details>
<summary>Building</summary>

### Windows build

Install Visual Studio 2022 with the C++ desktop workload and CMake 3.16 or
newer. The setup script downloads the OBS 32.2.2 runtime, source headers, and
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
