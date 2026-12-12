# AirSpot Slim 1.0.0

Production MCUboot application for nRF54L15. Hosted updates require AirSpot Health 3.9.0 or later on the stable channel. The ZIP contains the signed application only. Charging diagnostics are disabled in this build.

Use the ZIP for hosted updates. Verify both files with `shasum -a 256 -c SHA256SUMS` from this directory. The build record includes the image hash and signing key fingerprint.

Automated validation covered the firmware host suite and mobile parsing of this signed ZIP. No physical device was flashed during release preparation.
