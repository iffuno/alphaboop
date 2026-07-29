# Alphaboop control design v2

This document is the implementation contract for the multi-camera controls.
The tested pre-change firmware is preserved by the
`v0.2.0-multicam-tested` Git tag.

## Physical controls

The labels follow the buttons' positions on the front of the T-Display-S3.

| Context | Left button | Right button |
| --- | --- | --- |
| Camera count | Next option | Select |
| Camera discovery | Next device | Connect/select |
| Dashboard | Next control mode | Run selected action |
| REC mode | Next control mode | Tap to start armed cameras; hold to stop armed cameras |
| Any powered-on screen | Hold: DIM, then power-off countdown | Context action |
| Deep sleep | Hold through the one-second animation to wake | No action |

The power gesture moves with the navigation role to the left button. This keeps
the right button unambiguously responsible for actions, including the REC
tap/hold distinction.

## Selecting command targets

All configured cameras remain visible. `armed` is independent of `connected`:

- armed + connected: receives commands;
- unarmed + connected: monitored, but receives no command;
- armed + disconnected: remains selected and automatically receives commands
  again after reconnecting;
- unarmed + disconnected: remains visible and quiet.

For two to four camera slots, `TARGETS` appears in the ordinary mode cycle:

1. Left cycles to `TARGETS`.
2. Right opens the target editor.
3. Left cycles through C1…Cn and `DONE`.
4. Right toggles the highlighted camera, or confirms `DONE`.

Zero armed cameras is allowed. An action then reports `NO TARGETS` and sends
nothing. The default after camera selection is all cameras armed.

## REC semantics

REC is not sent as a blind group toggle:

- a short right press sends REC only to armed, connected cameras whose known
  state is not recording;
- a held right press sends REC only to armed, connected cameras whose known
  state is recording.

`FF02 / 02 D5` remains the source of truth. A command being transmitted does
not make the UI red.

## Disconnect and reconnect

After the initial set of slots has reached the dashboard, the dashboard is
sticky. Losing one camera never returns the whole device to discovery.

- The disconnected row becomes grey and says `DISCONNECTED`.
- Other cameras remain controllable.
- Background scanning looks for the saved BLE address.
- Reconnection is serialized and rate-limited.
- A recovered camera returns to the same slot and preserves its armed state.

## Initial recording state and timer limits

The firmware subscribes to `FF02` and also attempts an initial/periodic read
only when the camera advertises the characteristic as readable.

Sony's public FF remote profile is normally notification-only. It provides
recording state changes but no query command and no camera timecode. Therefore:

- a notification received after connection can establish the current REC
  state;
- if the camera does not emit a snapshot, the initial state remains unknown;
- a take started by Alphaboop gets an exact local elapsed timer;
- a take already running before connection can only get an approximate local
  timer beginning at the first observed REC notification;
- the actual camera timecode requires a different control plane such as the
  supported Wi-Fi/Camera Remote SDK path.

The UI must never imply that a locally counted timer is camera timecode.

## Unified startup animation

Cold boot and deep-sleep wake use the same one-second, code-rendered 8-bit
sequence:

1. stars accelerate from the centre into short perspective streaks;
2. the flight arrives at `ALPHABOOP`;
3. the title moves into the exact header position of the next screen;
4. the remaining UI draws without clearing that final frame.

Deep-sleep wake requires the left button to remain held for the whole
animation. Cold boot plays the same sequence without the hold requirement.
Frames are rendered through a TFT sprite so animation does not depend on
full-screen clears visible to the user.

## Hardware acceptance checklist

Run this before merging the branch into the stable release:

1. Cold boot and deep-sleep wake show the same animation; an early release
   during wake returns to sleep.
2. On the count and discovery screens, left moves and right confirms.
3. Connect two or more cameras and use `TARGETS` to arm only C1, then C1+C3,
   then none, then all.
4. Verify REC start/stop and C1 are sent only to armed slots.
5. Turn off one camera while another is recording. The dashboard and remaining
   controls must stay alive; the lost slot must say `DISCONNECTED`.
6. Turn that camera back on. It must reconnect into its original slot without
   changing its armed state.
7. Connect Alphaboop while a camera is already recording. Record whether FF02
   provides a snapshot, is readable, or remains unknown; keep the serial log.
8. Hold left through DIM and cancel the power countdown, then complete it.
   Right must never change brightness.
