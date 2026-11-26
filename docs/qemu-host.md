# QEMU host setup

The distro builds the OneKVM guest image. The desktop inside that guest starts
and stops when OneKVM sends power commands. QEMU itself runs on the Linux host.

## Run QEMU as a user service

The supplied user unit calls `run-vm.py`, which reads `main-launch.json` from
the same directory. Put the full QEMU command and its arguments in the
`command` array. Use the `environment` object for any extra environment
variables. Include the guest firmware and disk in the QEMU arguments.

```sh
install -d ~/onekvm-sim ~/.config/systemd/user
install -m 755 packaging/host/run-vm.py ~/onekvm-sim/
install -m 644 packaging/host/onekvm-sim-vm.service ~/.config/systemd/user/
~/onekvm-sim/run-vm.py --check
systemctl --user daemon-reload
systemctl --user enable --now onekvm-sim-vm.service
```

The user needs access to KVM through the `kvm` group. For a QCOW2 overlay,
keep its backing image accessible at the configured path.

See the [host hardware encoding instructions](../README.md#host-hardware-encoding)
to set up the VA-API service and shared frame transport. Leave the shared frame
file in place while either process has it mapped. For WebRTC on the LAN, see
[LAN discovery with QEMU user networking](lan-stun.md).
