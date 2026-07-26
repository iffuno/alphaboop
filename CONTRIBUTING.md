# Contributing to Alphaboop

Thank you for helping make a small remote less mysterious.

## First rule: do not fuzz the camera

The `FF00` Bluetooth Remote Control service is the project scope. The other Sony BLE services are not mapped well enough to treat as a playground. Do not submit blind writes, brute-force scans, or power-related commands. A camera that no longer responds is not a useful benchmark.

## Useful reports

An issue for a new camera model should include:

- exact body name and firmware version;
- the camera menu path used to enable Bluetooth Remote Control;
- whether pairing completed;
- `FF02` packets observed when starting and stopping movie recording;
- whether AF-ON, C1, or still shutter behaved as expected;
- a short serial log with Bluetooth MAC addresses redacted.

State what was observed, not what the protocol probably meant. The difference has kept many projects entertaining.

## Code changes

- Keep camera commands reversible and explicitly labelled.
- Treat `FF02 02 D5 20/00` as recording truth; a successful FF01 write is only a button press.
- Preserve the manual camera-selection flow. Alphaboop must not choose a camera without a human.
- Test on hardware when changing pairing, connection, or command code.
- Keep status copy concise. Dry is fine; unclear is not.

## Pull requests

Explain the camera and firmware used for testing, list the behavior before and after the change, and avoid bundling unrelated refactors. A small diff is a polite diff.

By contributing, you agree that your contribution is available under the repository's [MIT License](LICENSE).
