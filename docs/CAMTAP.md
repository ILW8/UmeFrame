# camtap: camera frames from XRService

The Frame's cameras are held open by Valve's tracking service, XRService, and SteamVR's tracked-camera API reports
no cameras on the Frame (`fht_camtest`, 2026-11-18). camtap gets us the raw camera frames at full rate without
patching XRService's code.

## How it works

`libfht_camtap.so` is loaded into SteamVR's processes with `LD_PRELOAD` (a systemd drop-in for `steamvr.service`).

- It **only activates inside XRService**; everywhere else it does nothing.
- It wraps `ioctl()` and only **watches** the standard V4L2 camera calls: "frame ready" (`VIDIOC_DQBUF`) and buffer
  setup (`VIDIOC_REQBUFS` / `VIDIOC_STREAMOFF`). The real call always runs first; its result, arguments and `errno`
  are passed back untouched. It keeps nothing per file descriptor, only which buffers of each camera it has shared.
- When a frame is ready and our daemon is listening on `/run/user/<uid>/fht-camtap.sock`, it shares that camera
  buffer with the daemon **without copying** (the buffer's dma-buf fd is sent once per connection, again if XRService
  swaps in another buffer; then a ~40-byte notice per frame). Extra calls it makes, both read-only: `VIDIOC_G_FMT`,
  and `VIDIOC_EXPBUF` for buffers the driver allocated, once per buffer per connection.
- No daemon listening: it tries to connect at most once a second and otherwise does nothing.
- It doesn't depend on XRService's version: it hooks the Linux camera interface, not Valve's code.
- When loaded into XRService it writes `/run/user/<uid>/fht-camtap.loaded` (XRService's pid).
- Before passing on a buffer XRService queued as a dma-buf, it checks the fd still is one (readlink of
  `/proc/self/fd`, and its size): if XRService closed it after queueing, the number may name another file by the
  time the frame comes back. A refused buffer isn't sent (that camera's frames stop rather than show the wrong
  memory), and the first refusal is added to the marker file as a second line.

Prior art for touching XRService at all: controller-utils (ptrace + fixed-address patches). camtap is deliberately
lighter: no code patching, no addresses.

## Use

```
bash ~/.cache/fht-install/frame_install.sh camtap-on --restart-steamvr     # enable (opt-in)
cat /run/user/$(id -u)/fht-camtap.loaded                                   # confirm it loaded into XRService
~/.local/share/frame-hand-tracking/bin/fht_camtap_dump 10                  # fps per camera + sample images
bash ~/.cache/fht-install/frame_install.sh camtap-off --restart-steamvr    # disable
```

Emergency off without the installer: delete `~/.config/systemd/user/steamvr.service.d/fht-camtap.conf`, then
`systemctl --user daemon-reload && systemctl --user restart steamvr`.

## Caveats

- The daemon reads a buffer while XRService owns it; once XRService re-queues it (a few frames later) the camera
  overwrites it. Readers must copy what they need promptly.
- If SteamVR's launcher strips `LD_PRELOAD` before starting XRService, the marker file won't appear; then we need a
  different way to load it.

## Tests

`tests/camtap/run_test.sh build` runs the shim against a fake V4L2 camera and a fake `XRService`, through to
`fht_camtap_dump` (frames, fps, PNG, metadata plane).

## Other Frame apps using the cameras or eye tracking (checked 2026-11-25)

- **Frametop** (desktop, has its own experimental hand tracking): `ft-camd` takes XRService's camera buffers
  read-only with `pidfd_getfd` (plus a `v4l2_dqbuf` tracepoint to know when a frame is ready), the same way
  FrameEyeCameraFeed does. It doesn't use `LD_PRELOAD` or change camera settings, so it and camtap can run side by
  side. Running both hand trackers at once costs CPU twice. Frametop's hands stay in its own desktop (no SteamVR
  driver); its FrameHands fork does draw hands in SteamVR, and running it with ours would mean two sets of hands.
- **frameeyeosc**, **Babble Frame Runtime**, **Frametop gaze**: read gaze from SteamVR's eye-tracking input or the
  eye service's shared memory (`/dev/shm/eye-server.mmap`, read-only). Their optional eye-camera features take the
  eye cameras' buffers from SteamVR's `eyetracking` process. None touch the tracking cameras or XRService.
- **Other mods on `steamvr.service`**: the installer keeps any existing `LD_PRELOAD` (ours first). A mod installed
  later that replaces `LD_PRELOAD` would drop camtap; the missing `fht-camtap.loaded` marker shows that.
