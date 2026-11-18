# TouchPlay — native playback window and command line

Windows x64 C++20 application serving one MP3/FLAC to a standalone Squeezebox
Touch. The coordinated Base/Radio candidate is deployed, and this application uses
PIN-free access on the trusted private network. Milestone 4 MP3 hardware
acceptance is complete. Milestone 5 single-instance/replacement work is
host-tested. The native playback window is implemented and host-qualified.
Physical acceptance of the Windows integration is pending.

## Build and test

Install Visual Studio 2022 with Desktop development with C++ and a Windows SDK.
From PowerShell in this repository:

```powershell
./tools/build.ps1
```

The bootstrap downloads CMake 3.31.6, TagLib 2.1.1, utf8cpp 4.0.6,
cpp-httplib 0.18.3 and nlohmann/json 3.11.3 into `.cache`, verifies the locked
SHA-256 values, and extracts missing tools/sources locally. No global install
or PATH changes are made. The VS x64 generator discovers the compiler without
a developer shell. Later builds can run offline with a populated cache.
`build/Release/touchplay_tests.exe` prints the individual test groups.

`out/TouchPlay.exe` uses the static MSVC CRT and statically linked dependencies;
its remaining DLL imports are Windows components. Python, Node, browsers,
services and a developer runtime are not required for playback. A separate
clean-machine run has not been performed. Builds are reproducible from pinned
inputs; byte-identical output across machines/toolchains is not promised.
Third-party notices and licenses accompany the executable in `out/`.

## Install Play on Touch

Keep the contents of `out/` together in the local folder you want to use.
Setup registers the executable in that folder. In Windows PowerShell opened as
administrator under the same Windows account you use for Explorer, run:

```powershell
.\setup.ps1 Install -Device 10.0.0.2
```

Right-click an MP3 or FLAC and choose **Play on Touch**. In Windows 11, open
**Show more options** first. Your default player stays in place. Playback runs
as your normal user. The setup rule allows inbound TCP on high ports only for
this copy of TouchPlay, from the selected Touch, on the Private network profile.
If the Touch uses a nonstandard control port, pass `-Port` to setup. To change
the target or move the executable, rerun setup from the desired folder.

Run `.\setup.ps1 Uninstall` from an administrator Windows PowerShell under the
same account to remove the two menu entries and that account's firewall rule.
You can then delete the package folder. TouchPlay stores no device credentials.
For environments that manage the firewall separately, `-ExplorerOnly` manages
the two menu entries from a regular PowerShell without changing firewall policy.

## Development playback

After deploying the coordinated Base/Radio milestone 4 candidate:

```powershell
./out/TouchPlay.exe --device 10.0.0.2 -- 'C:\Music\Artist\Track.mp3'
```

Run the same command with another filename to replace the current track. One
owner runs per Windows user, device IPv4 address and control port (including
across that user's desktop sessions). Further processes forward the absolute
filename through a local named pipe and exit after it is queued. The owner
reports validation errors in its window (or console with `--console`); a forwarding exit code of zero means
queued, not confirmed playback. Unsupported/unreadable files leave the current
track intact, including while paused. The old listener remains until the Touch
accepts the replacement, then closes; controls use the new session identity.

The pipe has a protected current-user-only DACL, rejects remote clients, bounds
filenames to 32,767 UTF-16 code units and queues at most eight launches. Pipe
operations and startup waits are bounded. If the owner is exiting, forwarding
can fail; launch again after it exits. A lost replacement acknowledgement is
retried with the same request ID while retaining both listeners. Cancel waits
for that acknowledgement before stopping the successor. If it cannot be
resolved within the recovery deadline, the app exits and the device lease
provides cleanup. No background process remains after playback terminates.

The default Base control port is 80; override with `--port <number>` if
necessary. The local Touch deployment enables `SB_TRUSTED_LAN=1`: playback
and browser management require no pairing PIN or cookie on its trusted private
IPv4 network. TouchPlay starts the session immediately when launched and never
calls the pairing endpoint or saves credentials. A Base deployment with paired
access enabled instead requires a different client; this CLI uses PIN-free access.

The Mini Player shows title, artist, album, prepared cover, confirmed Touch
state and elapsed/total time. Hover over the title or artist/album line to see
the full text. Unknown duration is labelled explicitly. Progress
comes from the Touch; it is never inferred from file transfer or a local timer.
The Pause button shows a play triangle after the Touch confirms playback is
paused. A paused session stays open. Use `<<` and `>>` to jump backward and forward
by 10 seconds. Drag the timeline or use its arrow keys to seek when the Touch
and the selected MP3 or FLAC support it. The timeline previews the requested time
and then displays the position confirmed by the Touch. When seeking is unavailable,
the window shows a read-only progress bar. **Volume −** and **Volume +** send one
volume step through the existing Virtual Touch remote controls. The buttons work while
playing or paused, and the Touch keeps its current volume when a track starts.
Stop or window close waits for the owned session's terminal
acknowledgement, then exits; minimization leaves playback running. Failures show
an inline explanation after releasing file/listener, sleep request and instance
ownership, so a new invocation can start while the error remains visible. The
Stop button becomes an × to dismiss the error.

Add `--console` before `--` for the CLI. P pauses, R resumes, S or Ctrl+C stops,
`[` and `]` seek 30 seconds backward and forward, and `-` and `+` adjust Touch volume. Console and GUI invocations share the same
per-device owner.
Deliberate sleep, lid actions, termination or network disconnection end file
availability; the Touch's lease provides cleanup when Stop cannot be acknowledged.
During a session the app prevents automatic system idle sleep, allows the screen
to sleep, and clears the request when playback ends.

The listener starts before Play submission and binds exclusively to the IPv4
interface selected by the route to the device, on an available high port. Only
the device IP and the two random token paths can retrieve data. Use setup to
grant Windows Firewall permission on the Private network profile.

## Contract and limits

* Wide-character read-only file access, including extended-length/Unicode paths;
  the stable file handle denies write/delete sharing for the session.
* TagLib identifies Layer III MP3/FLAC and reads title/artist/album and fast
  properties. The title falls back to the filename. Duration is omitted when
  unavailable; MP3 duration without Xing information can be an estimate. Tags are
  never written. Other codecs/containers are rejected even if renamed `.mp3`.
* Metadata reads have an 8 MiB block limit and a 32 MiB cumulative budget.
  Corrupt/oversized metadata fails before playback instead of triggering an
  unbounded scan. Compressed ID3 tags are not supported (zlib is disabled).
* Embedded front cover, then `cover.jpg`, `cover.png`, `folder.jpg`, `folder.png`,
  then a generic image. Artwork source limit: 8 MiB, 8192 pixels per side and
  16,777,216 pixels total. WIC applies JPEG EXIF orientation, preserves aspect,
  and emits a PNG no larger than 320×320 or 512 KiB. Broken artwork falls back.
* HTTP/1.0 and 1.1 GET/HEAD, fixed lengths, single byte ranges, suffix/open ranges
  and 416 responses. No compression, redirects or directory exposure. Streaming
  uses 64 KiB buffers. Four workers and eight queued connections are bounded;
  one audio body is allowed at a time, leaving workers for cover/HEAD.
  Request reads time out after three seconds. Response writes allow up to 60
  seconds without progress and cancel when the file server stops. Connections
  close after each response. The latest audio transfer error is recorded in
  `%LOCALAPPDATA%\TouchPlay\last-transfer-error.log`.
* WinHTTP runs on a session worker independent of the native message loop
  (or on the main thread in console mode),
  with no proxy, redirects, implicit authentication or persisted cookies. API
  responses are bounded to 8 KiB and each synchronous operation is timed out.
* Status polling is once per second while idle and also follows window controls.
  The heartbeat is every five seconds during the session. Create and playback
  command retries retain their IDs. Playback commands carry the accepted boot
  ID and generation, and the app checks status identity and revision.
  Audio EOF never ends the application: only confirmed terminal playback does.
* Control loss requests owner-guarded Stop, attempts bounded recovery for twelve
  seconds (plus an in-flight operation timeout), and exits with an error. The
  device lease remains the fallback. Failed/preempted/expired sessions exit 1;
  completed or explicitly stopped sessions exit 0.

For host-only real-process replacement acceptance, run
`python tools/test-repeated-launch.py` after building. This starts a fake Touch
on the laptop's private IPv4 address; it does not contact the physical Touch.

For interactive host-only window acceptance, run `python tools/window-fixture.py`
after building. Its fake Touch runs on the laptop and accepts commands on stdin.
Use `seekable` to load a track with long metadata and portrait artwork, and
`unknown` to check missing metadata, fallback artwork, and unknown duration.
`complete`, `fail`, and `offline` simulate terminal playback and unavailable control.
An optional JSON output filename records session and command identities,
executable hashes, and listener probes.

To validate the registered verbs without contacting the Touch, run
`powershell.exe -NoProfile -File tools/test-explorer-setup.ps1` in an account
without an existing TouchPlay registration. The test exercises both verbs via
the Windows shell and checks the complete argument list and removal.

Tray presentation is optional and has not been implemented.
