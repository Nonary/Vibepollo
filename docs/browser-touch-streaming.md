# Touch controls and optional streaming setup

## Play from a touchscreen

Start a browser stream with input forwarding enabled. Tap **Gamepad** at the bottom left, then choose Xbox, Mobile or iPad / Tablet. The choice is saved in this browser when local storage is available. The lock disables the player’s swipe-to-exit gesture while the controller is shown. The exit button and operating system gestures remain available.

For example, hold the left stick to move and tap A with another finger. Release both, switch layouts, and verify that no input stays active. An attached physical controller keeps its slot. Touch controls take the first available slot.

## Remote connections

The browser needs both HTTPS signaling and a working WebRTC media path. Keep the administration interface private. A private network can provide reachability between trusted devices. An HTTPS proxy by itself does not relay WebRTC media.

The host already accepts a JSON array in the service environment variable `SUNSHINE_WEBRTC_ICE_SERVERS`. For example, replace the placeholder with a STUN service you trust.

```json
[{"urls":["stun:stun.example.org:3478"]}]
```

STUN discloses the connecting address to its operator and may not establish connectivity through restrictive NATs. A TURN relay may be needed. Never commit credentials or personal endpoint addresses. Restart the host when idle to apply a changed service environment. Remove the variable and restart to undo. This example does not enable any external service, automatic port forwarding or public administration.

## Optional Windows audio workaround for FxSound

Use this only if Steam Streaming Speakers is installed and the host log repeatedly reports a default endpoint change followed by audio capture reinitialization. First try exiting FxSound manually during a stream. If that resolves the issue, the following preparation commands can automate it.

The [PowerShell example](../scripts/StreamAudio.ps1) **terminates FxSound**, which can discard unsaved settings. Save presets first. It targets the standard installation in the current interactive Windows session, remembers whether FxSound was open in the current user's registry, and relaunches it on undo. It does not install a driver or change startup settings. It is not executed by default.

1. Back up the current settings. Copy the reviewed script into an administrator-controlled folder, for example `C:\Program Files\Apollo\tools`.
2. Select `Steam Streaming Speakers` as the virtual sink and disable capture-only mode. This routes stream audio to the virtual device even if local playback is requested.
3. Add a preparation command pair for the desired application. Leave elevation **off**. Use these commands for **Do** and **Undo**, respectively.

```text
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -File "C:\Program Files\Apollo\tools\StreamAudio.ps1" Start
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -File "C:\Program Files\Apollo\tools\StreamAudio.ps1" Restore
```

4. Start the application, play audio, and end the application fully. Verify remote audio and local restoration. A disconnected but retained application can keep its preparation active. For a missed undo after a crash, run the Restore command in the same Windows session.

To undo the setup, end the app, remove the pair and restore the previous audio settings. Keep the normal PowerShell execution policy. If scripts are disallowed, use manual switching.
