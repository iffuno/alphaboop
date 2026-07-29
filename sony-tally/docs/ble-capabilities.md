# Sony Alpha: BLE capabilities found for the tally remote

## Scope and evidence

This document separates observations made with the paired ILCE-7M4 from
inferences about other Alpha bodies.  The connected camera identifies itself as
`ILCE-7M4`.  A future ILCE-7M5 must repeat the short verification test before a
feature is marked supported.

## The remote service: stable and suitable for the product

Service: `8000FF00-FF00-FFFF-FFFF-FFFFFFFFFFFF`

| Characteristic | Direction | Verified use |
| --- | --- | --- |
| `FF01` | ESP32 -> camera | Physical-button-equivalent commands |
| `FF02` | camera -> ESP32, notify | Ground-truth camera status changes |

The following FF02 packets were seen on the actual camera:

| Packet | Meaning | Product use |
| --- | --- | --- |
| `02 D5 20` | Recording actually started | red tally / start take timer |
| `02 D5 00` | Recording actually stopped | clear tally / freeze last take |
| `02 3F 20` | Focus acquired | focus-lock icon |
| `02 3F 00` | Focus not acquired | focus-search / no-lock icon |
| `02 A0 20` | Shutter active | still-photo feedback |
| `02 A0 00` | Shutter ready | still-photo feedback |

`02 D5` is the important distinction: it is a camera notification after the
recording state changes, not merely an acknowledgement that a button command
was sent.  The tally firmware must always use this notification as its source
of truth.

### Initial-state limitation

`FF02` is normally advertised as `Notify`, not `Read`. Public implementations
subscribe to it; they do not expose a safe “tell me the current REC state”
command on `FF01`. Alphaboop checks the characteristic properties at runtime
and performs an initial/periodic read only if that particular camera explicitly
allows it.

If no snapshot notification arrives after subscribing, the initial REC state
is unknown. This matters when the remote joins a camera that was already
recording:

- the UI must show an unknown state until a `02 D5` packet arrives;
- a timer started after joining an existing recording is marked approximate;
- the real elapsed take duration and camera timecode cannot be reconstructed
  from the FF remote service.

The local timer is useful tally information. It is not camera timecode wearing
a small hat.

What this service does **not** expose in public research or our tests:

- current AF/MF mode;
- ISO, aperture, shutter speed, white balance, picture profile, etc.;
- timecode, remaining card time, image transfer, or a live preview.

## Complete public command map for the FF remote service

The FF service emulates Sony's RMT-P1BT remote, not every physical control on
the camera body.  A `Down` command must be followed by its matching `Up`
command; the tally firmware uses an 80 ms hold for momentary buttons.

| Control available over BLE | FF01 payload(s) | What it means in practice |
| --- | --- | --- |
| Movie REC | `01 0F` down, `01 0E` up | Start/stop movie recording. Actual state must be taken from FF02 `D5`. |
| Still shutter, half press | `01 07` down, `01 06` up | Starts focusing / half-press. |
| Still shutter, full press | `01 09` down, `01 08` up | Takes a photo. Safe complete sequence: half-down, full-down, half-up, full-up. |
| AF-ON | `01 15` down, `01 14` up | Activates the function assigned to the camera's AF-ON button. |
| C1 | `01 21` down, `01 20` up | Activates the function assigned to the camera's C1 button. |
| Zoom Tele / Wide | `02 45 ss` / `02 47 ss` down; `02 44 ss` / `02 46 ss` up | Optical/power zoom controls when the camera/lens supports them. `ss` is a documented step/speed range. |
| Manual focus In / Out | `02 6B ss` / `02 6D ss` down; `02 6A ss` / `02 6C ss` up | Electronic focus movement when the camera/lens/mode supports it. `ss` is a documented step/speed range. |

The public sources do not agree on the human-facing direction labels of the
zoom/focus pairs, so a future UI must label them `FOCUS +`/`FOCUS -` and verify
the directions with the actual lens before using them in production.

### What "custom" really gives us

There are precisely **two** remote custom shortcuts: `C1` and `AF-ON`.
They do not set a camera option directly; each reproduces the corresponding
camera button. Configure the desired function in the camera's Custom Key/Dial
settings, then the tally remote invokes it. This is a powerful and safe way to
offer two user-chosen shortcuts (for example a focus-related function), but it
does not create direct BLE access to C2/C3/C4 or to arbitrary menu settings.

Public reverse engineering includes a full scan of FF command values `00` to
`FF`; no additional hidden button codes were found. A command remains a button
press: its ultimate effect depends on the camera mode, lens, and custom button
assignments.

## Other BLE services: not a safe settings channel

The camera exposes `CC`, `DD`, `EE`, and `BB` families in addition to `FF`.
The read-only macOS probe enumerated 21 notifiable characteristics, including
CC03/09/0F/10/0E/19/20/A1/A5/A9/21/61/71, DD01, EE03 and BB02/04/06/08.

Reading protected CC characteristics on the real camera returned either
`Encryption is insufficient` or `Authentication is insufficient`. This proves
that the Bluetooth-remote pairing used by FF is not enough to inspect or use
those fields. No writes were performed.

Published reverse engineering associates this family with Sony-app Wi-Fi
handover, FTP, location/time, and pairing/power functions. In particular,
unverified EE commands include a camera-power-off command. Never fuzz or write
these fields from the tally firmware.

## Safe next BLE investigation

`../work/SonyBleProbe.swift` compiles to
`../work/sony-ble-probe-readonly`.

- Default: notification subscriptions only; no camera writes and no reads.
- `--read-values`: additionally attempts protected reads for investigation.
- `--rec-test`: explicitly enables the old live REC test; never use casually.

The next useful BLE experiment is to establish the *Creators' App* pairing
path separately, then run the notifications-only probe while changing one
camera setting at a time. Until that has been done, CC/BB values are unknown
and must not be presented as usable status data.

## Wi-Fi (later phase)

Wi-Fi is a distinct control plane, not an extension of FF. Sony's Camera Remote
SDK / PTP(-IP) path supports much richer commands and, for supported bodies,
status/event notifications. It is the plausible route for settings and
timecode-related investigation, but it requires an SDK-approved connection and
must be evaluated separately from the reliable, low-power BLE tally link.
