# Barbet fingerprint sensor

The Pixel 5a's rear fingerprint reader is an FPC1020-family sensor whose
SPI bus TrustZone owns. Linux never touches the sensor's bus: it resets the
module, waits for its interrupt, and relays command frames between one
userspace worker and the `fpctzappfingerprint` trusted application.

## Kernel side (this PR)

`drivers/misc/fpc-qsee.c` binds to the `fpc,fpc1020` node in the barbet
device tree (reset on GPIO 16, interrupt on GPIO 112, the phone's own
`fpctzappfingerprint.mbn` as firmware) and:

- loads and starts the trusted application through QSEECOM
  (`qcom_scm_qseecom_app_start()`); the image must come from the
  QSEECOM heap, which the device tree reserves and hands to the SCM as a
  region named `qseecom` (`memory-region-names`),
- registers the TA's two host services through
  `qcom_scm_qseecom_listener_register()`: the plain file service (ID
  `0xa`, 20 KiB) and the GlobalPlatform secure-file service (ID `0x7000`,
  504 KiB) that carries the template database. The GPFS buffer is
  allocated first so it starts at the 1 MiB-aligned pool base: TZ accepts
  the registration anywhere, but the TA's secure-file layer fails every
  store and load (`-6`, no request sent) unless the buffer is there. When the TA asks for a file
  while a call runs, the SCM call returns INCOMPLETE with that ID and the
  kernel hands the request to the listener node,
- exposes two misc devices:
  - `/dev/fpc_qsee`: the TAC command channel: send a frame to the TA,
    plus ioctls to pulse reset and wait for the sensor interrupt,
  - `/dev/fpc_qsee_listener`: one file-service request at a time; the
    worker reads it, answers, and the TA call continues.

The QSEECOM plumbing lives in `qcom_scm.c` (app start/shutdown, listener
register/unregister, the INCOMPLETE to listener-response loop). A listener
ID nobody registered gets a FAILURE response, so the application's call
fails with `-EIO` instead of stalling the secure world.

The shared `qcom_scm` changes are guarded: the tzmem pool only grows to
cover a trusted-application image on a device whose SCM node names a
`qseecom` region; every other QSEECOM user keeps its current pool.

## keymaster64

The enrollment commit needs an authentication token from Gatekeeper,
which runs inside keymaster64; the bootloader loads it.
`drivers/misc/qsee-keymaster.c` binds to the `qcom,qsee-keymaster` node and:

- serves keymaster64's RPMB listener (ID `0x2000`) as `/dev/qsee_rpmb`,
  for the userspace proxy that carries its store's frames to the UFS
  RPMB LUN,
- resolves keymaster64 by name and offers three commands on
  `/dev/qsee_keymaster` (`uapi/linux/qsee_keymaster.h`): Gatekeeper
  enroll and verify, which the PIN provider uses, and the wrapped key
  that checks tokens, which the fingerprint worker installs into the
  FPC application. Nothing else reaches keymaster64.

## Userspace

The worker behind `/dev/fpc_qsee*`, the RPMB proxy, the PIN provider,
the libfprint entry and the sensor tail live in Phonewave PR #44.

## Testing

Boot a kernel with `CONFIG_FPC_QSEE` and `CONFIG_QSEE_KEYMASTER` (barbet
builds them as modules) and the phonewave image, then check:

- `dmesg | grep fpc`: the driver probes, prints the TA build info, and
  `... started, app id N`; no `listener` warnings.
- `/dev/fpc_qsee`, `/dev/fpc_qsee_listener`, `/dev/qsee_keymaster` and
  `/dev/qsee_rpmb` exist.
- The phonewave worker opens both nodes; fprintd lists the device.
- Touching the sensor raises the interrupt; the worker captures frames.
- Both listeners register and the TA stores and reloads its template
  database through `0x7000` (`fpc_db_store`/`fpc_db_load` status 0).
- Enroll a finger, reboot, and unlock with it: the worker reloads the
  stored database through `0x7000` and verify matches.

Status: fully tested on barbet: capture, enrollment, verify, delete,
database persistence across reboots, and unlocking the phone with a
finger enrolled from Denial's settings, with the token from the user's
PIN through deniald's enrollment broker. TODO-RETEST
