# Wi-Fi control feasibility: Sony tally remote

## Short answer

The T-Display-S3 hardware can run Wi-Fi and BLE together.  Its ESP32-S3 radio
supports 2.4 GHz 802.11 b/g/n and BLE; Espressif supports Wi-Fi station + BLE
connected coexistence by time-sharing the radio.

Wi-Fi control is technically possible, but it is a separate, medium-to-hard
project. It is not an extra BLE command and should not displace the reliable
BLE tally link.

## What Sony officially provides

Sony lists both ILCE-7M4 and ILCE-7M5 as Camera Remote SDK models and lists
Wi-Fi as a supported interface. This is the rich control plane: settings,
shutter release, and live-view capability depend on the model and firmware.
The underlying Camera Remote Command protocol is Sony's PTP extension and now
also supports PTP-IP.

However, the supplied SDK is for host operating systems (macOS, Windows,
Linux), not Arduino/ESP32 firmware. The lower-level command package is also
distributed to corporate customers. It cannot simply be linked into the tally
firmware.

## Why BLE cannot simply "turn on Wi-Fi"

Sony's Creators' App uses BLE while it provisions a camera Wi-Fi connection.
Our real-camera read-only probe showed that the corresponding `CC` service is
protected by a separate authentication/encryption flow. The Bluetooth Remote
Control pairing used by FF01/FF02 is insufficient for it. The CC family must
not be fuzzed: published research associates it with Wi-Fi credentials, FTP,
pairing, and power functions.

Therefore the product must **not** try to extract a Wi-Fi password or imitate
the smartphone handover protocol as its normal connection method.

## Recommended implementation path

1. Keep BLE as the permanent, low-power source of truth for tally (`FF02 D5`).
2. Configure the camera and T-Display onto the same **2.4 GHz** Wi-Fi access
   point, or use the camera's documented PC Remote Wi-Fi mode if it permits an
   ESP32 client.
3. Add a second transport module that implements the needed Sony PTP-IP
   session and only the small set of commands/status reads we choose.
4. Test whether the current camera firmware permits PC Remote Wi-Fi and
   Bluetooth Rmt Ctrl simultaneously. Do not assume it does; this is a
   camera-side mode compatibility question.
5. Fall back to BLE tally whenever Wi-Fi is unavailable or reconnecting.

The first hardware/software proof is modest: establish an IP connection from
the T-Display to the camera and enumerate the PTP device information without
changing any camera setting. Only after that do we add a safe read-only status
query, then one reversible setting read/write.

## Difficulty and risk

| Part | Difficulty | Why |
| --- | --- | --- |
| ESP32 joins a 2.4 GHz Wi-Fi network | Low | Standard Arduino/ESP32 capability. |
| Camera Wi-Fi setup | Medium | Sony PC Remote/Creators' App modes and credentials must be configured. |
| BLE + Wi-Fi radio coexistence on the board | Low-medium | Supported by ESP32-S3, but streaming would increase contention and power use. |
| PTP-IP session with the camera | Medium-hard | Sony's PTP extensions, session/reconnect handling, and model variance. |
| Rich settings/status UI | Hard | Requires mapping and testing exact properties per camera firmware. |
| Bluetooth smartphone-style Wi-Fi handover | Hard / not recommended | Separate protected Sony app protocol; no benefit over ordinary Wi-Fi setup. |

## Open-source precedent, not a drop-in dependency

Alpha-Fairy is an ESP32 Wi-Fi Sony remote using reverse-engineered PTP and is
strong evidence that the class of device is feasible. It names A7 IV as
theoretically PTP-compatible, not as a tested supported model, and reports
reconnection and variable command reliability. Use it as a research reference,
not a promise that its code can be flashed into this project.
