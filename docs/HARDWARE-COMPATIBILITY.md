# Hardware compatibility

| Handheld | Status |
| --- | --- |
| MSI Claw 8 AI+ A2VM / MS-1T52 | Reference target |
| MSI Claw 7 AI+ A2VM | Related Lunar Lake platform. Unverified as a complete system. |
| MSI Claw A1M | Incompatible Meteor Lake platform |
| MSI Claw A8 | Incompatible AMD platform |

## Reference configuration

- Intel Core Ultra 7 258V, 32 GB LPDDR5x, Arc 140V Xe2 graphics and Intel NPU 4 with `vpu_40xx` firmware.
- Intel BE200 Wi-Fi 7 and Bluetooth 5.4. LaneVertex needs additional adapters for simultaneous links.
- Lunar Lake SOF audio with matching ALSA UCM profiles for speakers and microphones.
- 8″ 1920×1200 VRR touchscreen at 120 Hz or the 60 Hz efficiency setting.
- Built-in MSI Xbox 360–compatible gamepad and a separate left-face Home key. Check both input paths after changing kernels.

## Platform staging

[stage-claw-platform.sh](../stage-claw-platform.sh) expects a running Claw 8 AI+ A2VM with kernel `7.3.6_1`. Run `sh stage-claw-platform.sh platform-stage` with a new destination. It collects host-specific files including modules, firmware and UCM profiles. Review redistribution rights and keep the kernel and modules together.

For a Claw 7 port, check DMI identification, panel modes, touch coordinates, Home key events, audio routing and suspend/resume on the device. The Claw 8 staging guard rejects other model names. Sharing a processor family does not establish image compatibility.
