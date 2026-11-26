# LAN discovery with QEMU user networking

QEMU user networking forwards the web and SSH TCP ports, while WebRTC uses UDP
ICE candidates. Public STUN servers can send two clients on the same LAN through
the router's public address. A STUN Binding listener on the QEMU host's LAN
address lets both clients discover LAN candidates.

The optional Python helper answers anonymous IPv4 Binding requests using the
source address and port observed by its UDP socket. It preserves transaction
IDs, validates fingerprints and packet lengths, and rejects unsupported
required attributes. It provides address discovery only, with no TURN relay.

Install `src/host/stun-server.py` as `~/onekvm-sim/stun-server.py`, and
`packaging/host/onekvm-sim-stun.service` in `~/.config/systemd/user/`.
Create `~/onekvm-sim/stun.env` with the host's actual LAN address:

```text
ONEKVM_SIM_STUN_LISTEN=<host-lan-ip>
```

Then run:

```sh
systemctl --user daemon-reload
systemctl --user enable --now onekvm-sim-stun.service
```

Allow LAN clients to reach that address on UDP 3478. Set the guest's
`network.webrtc.stun` to newline-separated URLs, keeping public fallback servers
when clients also connect from other networks:

```text
stun:<host-lan-ip>:3478
stun:stun.cloudflare.com:3478
stun:stun.l.google.com:19302
```

Use the host's LAN address in the URL. `10.0.2.2` and loopback do not give LAN
clients the same reachable address. Start a new WebRTC connection after changing
the URLs, then check the selected ICE pair and the acknowledged path MTU in
Core's log. This does not require fixed UDP forwarding rules or a Core build.

Validate the helper with `python3 tests/host-stun.py` and with a real browser
through the guest. The LAN address must be updated if the host changes networks.
