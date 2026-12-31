# Touch controls and optional streaming setup

## Play from a touchscreen

Start a browser stream with input forwarding enabled. Tap **Gamepad** at the bottom left, then tap the layout name to choose Xbox, Mobile or iPad / Tablet. The choice is saved in this browser when local storage is available. Tap outside the controls to interact with the desktop.

Each time you show the gamepad, it locks the player’s swipe-to-exit gesture. In fullscreen on touch Safari, tap the lock to allow swiping down from the exit hint. The exit button and operating system gestures remain available.

For example, hold the left stick to move and tap A with another finger. Release both, switch layouts, and verify that no input stays active. An attached physical controller keeps its slot. Touch controls take the first available slot.

## Remote connections

The browser needs both HTTPS signaling and a working WebRTC media path. Keep the administration interface private. A private network can provide reachability between trusted devices. An HTTPS proxy by itself does not relay WebRTC media.

The host already accepts a JSON array in the service environment variable `SUNSHINE_WEBRTC_ICE_SERVERS`. For example, replace the placeholder with a STUN service you trust.

```json
[{"urls":["stun:stun.example.org:3478"]}]
```

STUN discloses the connecting address to its operator and may not establish connectivity through restrictive NATs. A TURN relay may be needed. Never commit credentials or personal endpoint addresses. Restart the host when idle to apply a changed service environment. Remove the variable and restart to undo. This example does not enable any external service, automatic port forwarding or public administration.

## Optional Windows audio workaround for FxSound

Use this only if Steam Streaming Speakers is installed and the host log repeatedly reports default endpoint changes and capture reinitialization. First verify that closing FxSound manually fixes the problem. Save presets before testing. The [helper](../scripts/StreamAudio.ps1) **terminates FxSound** and can discard unsaved changes.

### Migration from application commands

Remove only the old StreamAudio.ps1 pairs from preparation and pause/resume commands. Leave unrelated commands intact. A browser desktop stream can skip application launch entirely, while a failed preparation command can abort a Moonlight launch with Windows error 740. Do not elevate these commands.

### Run in the Windows user session

1. Save your existing sound settings. Select Steam Streaming Speakers as the virtual sink and disable capture-only mode. This routes stream audio to the virtual device even if local playback is requested.
2. Keep [WatchSteamAudio.ps1](../scripts/WatchSteamAudio.ps1) and StreamAudio.ps1 together in a trusted directory. Review both before running. Start the watcher from that directory in a normal Windows PowerShell session.

~~~powershell
.\WatchSteamAudio.ps1
~~~

For a custom installation, pass `-LogDirectory` followed by the path to the host's log directory. The watcher requires one present Steam Streaming Speakers endpoint, readable information-level `sunshine-*.log` files and the standard FxSound installation. Use a host build that logs `Assigned audio sink` after successful routing. Older builds that log only `Selected audio sink` will leave FxSound running because the request can still fail or be cancelled. The watcher runs only in the current interactive session and ignores logs created before the current host process started. It reads local logs and never sends them anywhere.

3. Start a browser desktop stream or Moonlight session. Verify that Steam receives the audio and that the repeated default changes stop. End the application completely. When the host logs that it is restoring audio or the host exits, the watcher waits two seconds before restarting FxSound if it was running. A retained app can keep audio until it ends. Reconnection cancels a pending restore.
4. Optionally add a shortcut in the current user's Startup folder that runs powershell.exe with -NoProfile -File followed by the quoted full path to WatchSteamAudio.ps1. Do not run both the watcher and the old command pairs. Keep the system's normal execution policy in place.

Stop with Ctrl+C. To revert, remove any startup shortcut and restore your original audio settings. After a crash, run the following in the same Windows session to restore FxSound if the helper recorded it as previously running.

~~~powershell
.\StreamAudio.ps1 Restore
~~~

The watcher depends on the log messages emitted by the current Windows host. If those messages change, stop it and switch manually. Run the synthetic regression tests from the repository root with the following command. They do not control any real audio process.

~~~powershell
.\scripts\tests\test_stream_audio.ps1
~~~
