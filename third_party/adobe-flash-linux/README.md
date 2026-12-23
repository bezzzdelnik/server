# Adobe Flash Player 32.0.0.465 for Linux

These files are proprietary Adobe runtime binaries and the public NPAPI headers.
They are stored here so a Linux CasparCG build can embed the same AVM2 engine
that the Windows Flash module uses through `Flash.ocx`.

CasparCG itself remains GPL. Adobe Flash Player remains under Adobe's license.
Do not treat these binaries as CasparCG source.

## What CasparCG actually loads

The Linux Flash module `dlopen`s:

```
third_party/adobe-flash-linux/npapi/libflashplayer.so
```

or the path in `CASPARCG_FLASH_PLUGIN`, or `libflashplayer.so` next to the
CasparCG binary.

The projector binaries are included only as a playback reference. They are
standalone GTK applications and cannot be embedded as a CasparCG producer.

PPAPI is included for completeness. CasparCG uses NPAPI, because that is the
embeddable Linux plugin API closest to the Windows ActiveX control.

## Runtime policy

Flash Player 32 blocks local SWF files unless allowlisting is enabled.
Install `mms.cfg` as `/etc/adobe/mms.cfg` or `~/.adobe/mms.cfg`.

## Verify

```
cd third_party/adobe-flash-linux
sha256sum -c SHA256SUMS
```
