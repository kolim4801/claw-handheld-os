# Handheld power optimization

The 20-round tuning effort reported these idle readings on the reference handheld.

| Measurement | Before | After | Reduction |
| --- | ---: | ---: | ---: |
| SoC | 0.863 W | 0.657 W | 0.206 W (23.9%) |
| BAT1 | 2.099 W | 1.861 W | 0.238 W (11.3%) |

BAT1 measures whole-device discharge and includes the SoC. Do not add the two readings. These are reference observations, not guaranteed battery life. For comparisons, hold brightness, refresh rate, radios, peripherals and thermal state constant. Compare averages over equal unplugged idle intervals.

## Runtime policy

The [C11 governor](../services/services/claw-power-mode.c) watches a process through a Linux pidfd so process exit can restore idle policy without polling a reusable PID.

| Mode | CPU energy preference | RAPL sustained / short |
| --- | --- | --- |
| Idle | power | 8 W / 12 W |
| Game | balance_power | 12 W / 16 W |

Power limits are ceilings. Actual use depends on load and firmware. Intel Xe uses the `power_saving` profile where available. The 60 Hz VRR setting reduces display work compared with 120 Hz.

## Background work

- The application runtime uses `bwrap --unshare-pid --die-with-parent` to end sandbox descendants with their session and avoid orphan processes.
- The getty fix targets a once-per-second (1 Hz) wakeup. Check for repeated service restarts if idle consumption rises.
- `noatime,commit=60` reduces ext4 metadata writes but increases the window for losing recent changes on sudden power loss.
- `nmi_watchdog=0` disables the NMI hard-lockup watchdog, trading diagnostic coverage for lower overhead.
