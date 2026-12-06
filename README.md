# onekvm-virtual-target

A virtual computer for OneKVM to control. It provides a desktop, accepts
keyboard and mouse input, and responds to power and reset commands. The
desktop runs under systemd-nspawn inside the OneKVM x86_64 QEMU guest, with
Openbox and either Xvfb or accelerated Xorg.

| Component | Role |
| --- | --- |
| `container-desktop.so` | Video backend. Maps the container's XWD framebuffer file and encodes H.264 with x264 or the optional host VA-API service. No signal while the container is off. |
| `sim-capture` | Container helper for accelerated Xorg: copies the root image and cursor into the same XWD source format. |
| `onekvm-device-container-power` | Power provider (`org.onekvm.Device1`). Power short starts or gracefully stops `onekvm-sim-desktop.service`, power long kills it, reset restarts it; the PWR LED follows its state. |
| `onekvm-sim-input` | Replays keyboard and mouse events into the container through XTEST. Core's HID gadget loops back through Dummy HCD, so its reports arrive as evdev devices. |

## Container image

OpenEmbedded builds `onekvm-sim-session` from this repository and assembles
the desktop from OE packages in the `onekvm-sim-desktop` image recipe.
The OneKVM system image includes the assembled root at
`/usr/share/onekvm/sim/desktop`. To change the installed applications, edit
the desktop image recipe in the distro's x86 QEMU layer.

Build the QEMU system image from `onekvm-distro`.

```sh
make ONEKVM_MACHINE=onekvm-qemux86-64 build image
```

Set `ONEKVM_DEBUG_WORKTREES=onekvm-virtual-target` for a build from the local
source worktree. The layered build still uses the distro's usual OE build
environment. It assembles the desktop without a separate container build.

## Runtime paths

| Path | Content |
| --- | --- |
| `/run/onekvm-sim/x11/X0` | X server socket, bind-mounted from the container |
| `/run/onekvm-sim/fb/Xvfb_screen0` | Framebuffer file read by the video backend |

Both are removed when the container stops, which is how the backend detects
power-off.

Video reads remain paced while the desktop is off: the backend converts
`/data/onekvm/cache/no-signal/current/1280x720.nv21` to I420 and encodes that
artwork instead of retaining the last desktop frame. `source_signal_present`
still reports no signal. Missing or invalid artwork produces a limited-range
black frame; replacement artwork is reloaded when its file identity or mtime
changes. `ONEKVM_NO_SIGNAL_CACHE` overrides the cache root for tests.

Source calls must not wait indefinitely for a desktop to appear. Core serializes
them, so a blocked read also prevents signal queries. Power-on maps the new Xvfb
file and resumes desktop frames in the existing stream, without restarting Core.

Debug overrides: `ONEKVM_SIM_FB`, `ONEKVM_SIM_X11`, `ONEKVM_SIM_INPUT_PHYS`,
`ONEKVM_SIM_UNIT`, `SIM_RESOLUTION`, `SIM_DISPLAY_BACKEND` (`xvfb` or `virtio`)
and `SIM_CAPTURE_FPS` (1–60, accelerated capture only).

## Tests

With the native development dependencies installed:

```sh
cmake -S . -B /tmp/onekvm-sim-build -DBUILD_TESTING=ON
cmake --build /tmp/onekvm-sim-build
ctest --test-dir /tmp/onekvm-sim-build --output-on-failure
```

`fb-source-lifecycle` verifies bounded reads with the desktop initially off,
ten framebuffer removal/replacement cycles, new geometry and pixels after
power-on, NV21 artwork conversion/replacement, and missing-artwork fallback.
The original indefinitely waiting read fails this test's watchdog.

`python3 tests/remote-encoder.py -v` builds the native remote client and checks
packet ownership, PTS, keyframe requests, malformed replies, reconnects and
timeouts against independent TCP peers. It needs a C compiler, pkg-config and
liblz4 development files. `tests/host-vaapi.py --help` describes the optional
real-GPU protocol/Annex B decode test, including shared-memory slot exclusion.
`python3 tests/x11-capture.py` builds and exercises the capture helper with
native Xvfb. It needs a C compiler, pkg-config, X11/Xext/Xfixes development
files, Xvfb, and xsetroot. It verifies actual pixels, MIT-SHM and XGetImage,
geometry, and cleanup after X server loss.

## Host hardware encoding

See [QEMU host setup](docs/qemu-host.md) for the optional host services.
For LAN clients behind QEMU user networking, see [local STUN discovery](docs/lan-stun.md).

The optional native host service encodes H.264 through FFmpeg's `h264_vaapi`.
The guest sends I420/NV12 frames through shared memory or lossless LZ4 over QEMU
user networking and receives Annex B access units with the original frame PTS.
Framebuffer conversion remains on the CPU. The TCP path needs no guest GPU
driver, kernel change or PCI passthrough.

### Host setup

On the native Linux host, install a C compiler, pkg-config, FFmpeg development
headers/libraries (`libavcodec`, `libavutil`), liblz4 development files, and the
VA-API driver for its GPU.
FFmpeg 7.1 is tested. The service user needs access to the selected render node.

```sh
make -f host/Makefile
install -d -m 700 ~/onekvm-sim/encoder/bin ~/.config/systemd/user
install -m 755 .cache/host/onekvm-sim-vaapi-encoder ~/onekvm-sim/encoder/bin/
install -m 644 packaging/host/onekvm-sim-encoder.service ~/.config/systemd/user/
install -m 600 /dev/null ~/onekvm-sim/encoder/runtime.env
(umask 077; head -c 32 /dev/urandom > ~/onekvm-sim/encoder/token)
systemctl --user daemon-reload
systemctl --user enable --now onekvm-sim-encoder.service
```

Create the token once; preserve it when upgrading the executable. The supplied
user unit uses `/dev/dri/renderD128` and listens only on `127.0.0.1:17997`.
Use a unit override to select a different render node or `--port`. For a private
FFmpeg runtime, place its `LD_LIBRARY_PATH` and optional `LIBVA_DRIVER_NAME` in
`runtime.env`. Enable user lingering if this service must run without a login.
Host native builds use this Makefile; guest packages use `onekvm-distro`'s
layered Make workflow.

### Guest setup

Securely copy the same **binary, exactly 32-byte** token to
`/etc/onekvm/sim-encoder.token` in the guest with mode `0600`, readable by Core.
Do not put the token in Git, environment values, command arguments or logs.
Create `/etc/systemd/system/onekvm.service.d/30-sim-host-encoder.conf`:

```ini
[Service]
Environment=ONEKVM_SIM_ENCODER_ENDPOINT=10.0.2.2:17997
Environment=ONEKVM_SIM_ENCODER_TOKEN_FILE=/etc/onekvm/sim-encoder.token
```

Then run `systemctl daemon-reload` and `systemctl restart onekvm.service` in
the guest. With QEMU's default user network, `10.0.2.2` reaches the host's
loopback listener; no LAN listener or extra QEMU host forwarding is needed.
The authenticated transport is unencrypted and intended for this trusted local
QEMU path. Only IPv4 endpoints are supported.

An absent or empty `ONEKVM_SIM_ENCODER_ENDPOINT` selects the existing x264 path.
When the endpoint is set, failures are reported and the client reconnects;
there is no silent software fallback. Connection attempts wait up to 500 ms,
socket I/O has a 2 s timeout, and failed sessions have a 1 s reconnect backoff.
Recovery and changes to geometry, pixel format, quality or encoder configuration
open a fresh session beginning with an IDR. A host service restart therefore
does not require a Core or VM restart. To switch back manually, clear the
endpoint in a drop-in and restart Core.

### Rate control and scope

H.264 uses constrained baseline, no B frames and `async_depth=1` to return one
access unit for each submitted frame. Automatic GOP remains half the target FPS.
With zero requested bitrate, the host uses CQP from the existing quality-to-CRF
mapping, clamped to the configured QP bounds; x264 uses CRF. An explicit bitrate
selects VA-API VBR with that target/maximum and a one-second buffer; x264 uses
ABR. These rate-control modes do not guarantee equal output bitrate or quality.
The hardware driver chooses VBR frame QPs; `initial_qp` does not seed its VBR
controller. This encoder supports H.264; VirtIO desktop OpenGL is configured
separately below and does not expose VA-API encoding to the guest.

The guest still captures/converts raw frames before transport. At
1280×720×30 the uncompressed I420 data is about 41.5 MB/s. LZ4 compresses each
frame independently; incompressible frames stay raw. This reduces QEMU user
network overhead on repeated desktop pixels without changing image quality.
It adds one raw-frame-sized scratch buffer on both sides and costs compression
CPU; traffic reduction depends on the content. Large dynamic images can cost
more CPU and lose frame rate on the TCP path. Measure the full workload before
enabling it; shared memory avoids raw-pixel traffic through QEMU networking.
When measuring CPU savings, count **QEMU plus the host encoder**; the guest Core
CPU is already included in QEMU. Also account for host RSS and GPU memory.

### Shared raw frames with ivshmem

Use matching host and guest versions. Create a private 32 MiB regular file once,
readable by the encoder and writable by QEMU. Do not truncate, replace or delete
the file while either process maps it. For example, on the host:

```sh
encoder_shm="$HOME/onekvm-sim/encoder/frames"
test ! -e "$encoder_shm" && (umask 077; truncate -s 32M "$encoder_shm")
```

Add `--shm-file /absolute/path/to/frames` to the host encoder command and add
these options when starting QEMU:

```text
-object memory-backend-file,id=encoder-memory,share=on,mem-path=/absolute/path/to/frames,size=32M
-device ivshmem-plain,memdev=encoder-memory,addr=0x10
```

In the guest encoder drop-in add:

```ini
Environment=ONEKVM_SIM_ENCODER_SHM_FILE=/sys/bus/pci/devices/0000:00:10.0/resource2_wc
```

The example PCI address assumes the device is attached to bus 0; inspect the
actual PCI layout and resource size before using it. Core needs `CAP_SYS_RAWIO`
to map this resource (included in the OneKVM service). The WC mapping and full
store fence make the pixel writes visible before the frame notification.

The host reserves the single shared slot for one authenticated connection
before acknowledging initialization. The guest then copies one packed frame
into the slot and sends only its header over TCP; the encoded reply completes
ownership of that frame. Other shared sessions are rejected until the owner
disconnects. Each VM needs its own file and host encoder process. Authentication
does not isolate pixels from a guest that already maps the same memory.

Logs show `transport=shared-memory` in Core and `wire_bytes=0` for raw pixel
payloads at host session completion. Headers and encoded H.264 still use TCP.
There is no silent fallback if the resource is missing, too small or busy.
Clear `ONEKVM_SIM_ENCODER_SHM_FILE` to use TCP/LZ4 again, or clear the encoder
endpoint to use x264. Desktop GL and shared-memory encoding are independent.

### Wire format

All integers are unsigned, big endian. Each connection owns one encoder.

| Message | Layout |
| --- | --- |
| Initialization (76 bytes) | `OKVAAPI1` (8 bytes), token (32 bytes), then nine u32: width, height, FPS, GOP, QP, bitrate in kbit/s, pixel format (1=I420, 2=NV12; OR `0x80000000` for shared memory), minimum QP, maximum QP |
| Initialization ACK | 16 zero bytes |
| Frame / encoded reply | u32 payload length, u32 flags, u64 original PTS in nanoseconds, then payload |
| Flags | `1` requests an IDR / identifies a keyframe; request-only `2` marks an LZ4 block; request-only `4` identifies pixels in the reserved shared slot; `0x80000000` is an error reply with a short text payload |

Frames are tightly packed, even, 16–4096 pixels per axis; FPS is 1–60, GOP
1–10000, QPs 0–51, and bitrate at most 100000 kbit/s. Encoded packets are bounded
to 32 MiB and the host accepts at most four concurrent connections. The client
rejects unknown flags, mismatched PTS and invalid packet lengths before exposing
packets to Core. Its returned packet storage remains owned by the encoder.
Compressed requests must decompress to exactly one packed frame; malformed
blocks are rejected. Install matching host and guest versions when enabling
compressed transport.
In a shared session each request must carry flag `4` and exactly the raw frame
size in its length field, with no following TCP pixel payload. The session must
not mix shared and TCP frames. Encoded replies retain their normal payloads.

## Desktop GPU acceleration

The default desktop remains Xvfb. The optional `virtio` backend starts Xorg with
the modesetting driver and glamor, backed by Mesa VirGL. It requires the QEMU
image's built-in DRM VirtIO GPU and virtual-terminal support, host virglrenderer,
and a render node accessible to the QEMU user. Start QEMU with:

```text
-vga none
-display egl-headless,rendernode=/dev/dri/renderD128
-device virtio-gpu-gl-pci,xres=1280,yres=720,max_outputs=1
```

Create a drop-in for `onekvm-sim-desktop.service`:

```ini
[Service]
Environment=SIM_DISPLAY_BACKEND=virtio
Environment=SIM_RESOLUTION=1280x720x24
Environment=SIM_CAPTURE_FPS=60
```

Reload systemd and restart that desktop service. The launcher binds only the
guest DRM nodes and VT devices into the container. `sim-capture` reads the Xorg
root image with MIT-SHM (XGetImage fallback), composites the cursor, and publishes
the existing framebuffer format. Geometry changes replace the mapped file;
stopping Xorg or the helper removes it so no-signal and power-cycle recovery retain
their existing semantics. Keyboard and mouse still arrive through XTEST.
RandR shrink operations can race a root-image read; transient size mismatches
recreate the capture image with bounded retries. In live geometry tests, check
the desktop PID and source-signal state as well as browser dimensions: the
1280×720 no-signal artwork alone must not count as successful desktop recovery.

Check `glxinfo -B` inside the desktop container: the renderer must be `virgl`
with `Accelerated: yes`. GPU rendering still uses CPU readback, conversion and copies. Plain `virtio-gpu` has no shared host 3D
acceleration, and adding any VirtIO GPU does not accelerate Xvfb.

Full PCI GPU passthrough assigns the device exclusively to the guest; it is
separate from VirtIO/VirGL graphics sharing and the shared host encoder above.

## License

GPL-2.0-or-later. `src/video/x264_encoder.c` comes from `onekvm-generic-v4l2`.
