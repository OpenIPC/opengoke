# media.ko

What the SDK v2.1.0 `media.ko` of the GK7102C-A answers to, as a plan for replacing it.
Written so far: the video input (`vi.c`), image processing (`image.c`) and overlays
(`overlay.c`). The rest is still the SDK's, so there is no open `media.ko` to load yet.

`/dev/gk_video` takes 250 ioctls in twelve groups (`tools/ioctl-map.py media.ko` lists
them). OpenIPC's streamer used 56 of them in a start with two H.264 streams, a JPEG one
and overlays. Those come first; the video output and the decoder are not planned.

| Type | Handler | For | Accepted | Used by the streamer |
|---|---|---|---|---|
| `v` | `SYS_Ioctl` | system: state, preview, buffers | 37 | `80047652` `40047654` `80047670` `40047673` `80047674` `4004767b` `00007681` `40047683` `80047684` `c0047686` `40047687` `4004768c` `4004768d` `4004768f` `c0047690` |
| `s` | `VI_SOURCE_Ioctl` | sensor | 31 | `80047301` `80047302` `40047303` `80047303` `40047304` `80047304` `80047305` `40047307` `40047308` `4004730b` `80047315` `40047316` `80047319` `8004731a` |
| `i` | `VI_ADAPTER_Ioctl` | capture adapter | 5 | `80046920` `40046921` |
| `e` | `VENC_ENCODE_Ioctl` | encoder | 54 | `40016518` `40046528` `c004652a` `40046533` `80046537` `40046538` `4004653c` `4004653d` `c004653e` `4004653f` `c0046540` `40046541` `40046542` |
| `d` | `VDEC_Ioctl` | decoder | 19 | none |
| `p` | `ISP_Ioctl` | image processing | 43 | `40047000` `80047001` `40047008` `4004700a` `4004700b` `40047018` `4004701a` |
| `o` | `REGION_OVERLAY_Ioctl` | overlays | 3 | `40046f00` |
| `P` | `REGION_PM_Ioctl` | privacy masks | 4 | none |
| `a` | `CAP_CAPTURE_Ioctl` | still capture | 12 | none |
| `m` | `media_drv_ioctl` | memory maps | 18 | `80046d00` `80046d04` `80046d05` `80046d10` |
| `$` | `VO_SOURCE_Ioctl` | video output | 22 | none |
| `#` | `VO_SINK_Ioctl` | video output | 2 | none |

`/dev/gk_fw` loads the DSP firmware, which our `hal.ko` has done by then.

## Seen in the SDK's module

- `ISP_Ioctl` copies some tables from the user with `memcpy`, not `copy_from_user`: a
  bad pointer there is an oops.
- Some replies carry kernel stack past the end of a name.
- It takes a mutex in a tasklet, and leaves a timer running when it is unloaded.
- Random arguments crash it in about four of ten test rounds. Ours has to refuse them.

## Video input

`vi.c` has the sensors, the input's settings, and the `s` and `i` ioctls.

Left out, because nothing in OpenIPC's image uses it: `/proc/driver/sensor`, which read and
wrote the sensor's registers, `/proc/goke/video_video`, `video_frame` and
`video_frame_last_pixel`, the delay of the frame interrupt, the getters and setters that
`sensor.ko` does not implement, and the adapter commands it does not give.
`/proc/goke/video_sync` stays: libimage's exposure loop waits on it.

Different on purpose:

- The exposure is given to the sensor in a tasklet, which no longer takes a mutex.
- The sensor's 125 KiB table no longer needs contiguous memory.
- A bad pointer is `-EFAULT` everywhere; the SDK's went on with zeros, or read it directly.
- Structures go to the user without what was on the kernel's stack.
- The frame interrupt still works after a suspend.

## Image processing

`image.c` has the `p` ioctls: some thirty settings, each a structure of the user's that
becomes a command to the DSP, with tables that are copied to where the DSP reads them, and
the statistics of a frame for the exposure and white balance loop. Both variants of the
settings are there, the GK7102C's and that of the older chips.

Different on purpose:

- Tables are taken with `copy_from_user`. The SDK's read them directly.
- `40047015` gives the DSP the address of the copied table. The SDK's copies it, and then
  gives the DSP the user's address. `40047016`, the newer form, is right in both.
- The memory for the fixed pattern correction, 1 MiB, is taken when that is first used.
  OpenIPC's streamer does not use it.
- The size in `40047016` has to fit the table.
- The tables' defaults are written back from the cache before the DSP can read them.
- The pointers to the statistics, which an interrupt changes, are read under a lock.

## Overlays

`overlay.c` has the `o` ioctls. An area whose picture is not all in the user's mapping of
the overlay memory is refused; the SDK's gave the DSP address 0 for it, and cleaned the
cache at whatever address it was, which faults where there is no page.

Left out: `c0046f02`, which picks the overlay for the video output, and the option to keep the
noise reduction out of the areas of an overlay, which needs the privacy masks. OpenIPC's
streamer does not turn it on.

## Testing a replacement

`tests/test_media.py` runs two builds side by side against a model of the camera
(`tests/machine.py`) and compares what reaches the user, the registers, the sensor and the
DSP. Either build can be the SDK's with single parts replaced: `media.ko+vi.o+image.o`.
`tests/test_vi.py` and `tests/test_image.py` call the parts directly and reach what the
streamer does not.

All the parts there are, linked into the SDK's `media.ko` in the place of its own, run
OpenIPC's GK7102C-A image on the QEMU model: both H.264 streams, the JPEG and the overlays.
No camera has run any of it.
`tests/streamer.txt` is the streamer's start, recorded on the QEMU model. Replayed
against the SDK's module it gives the DSP the same 49 commands in the same order as there.

`tests/test_vi.py` calls the video input's functions directly, with random arguments and a
made-up sensor. Of 90 copies of `vi.o` with one instruction changed, short runs of the two
tests catch 73. Most of the other 17 do the same as before, such as a mask over bits that are
0 already. Not looked at: what the interrupt handlers return, and choosing another sensor
while the camera runs. The tests did not notice when `video_sync` was missing; the QEMU model
did.

`tests/test_image.py` gives every setting its tables, lets the statistics arrive, and changes
the chip, the state and the sensor on the way; the memory written back for the DSP is compared
too. Of 110 copies of `image.o` with one instruction changed it catches 93, of 50 of
`overlay.o` 47. The rest were looked at: bits that the next instruction masks, and a byte more
cleared or copied on our own stack. Not tested: the statistics' locking against an interrupt
in the middle of it.

How much `test_media.py` notices in the SDK's module: of 120 copies of the SDK's module, each with one branch, store or
constant changed in code the start reaches, it catches 83. 10 of the other 37 are in the
setup of the preview (`SYS_Enable_Preview` and what `SYS_Ioctl` and it call), the rest spread
over the encoder's time stamps, the video output and the message handling. Whether those
changes have no effect or the test does not look where they do is not known: the preview
needs a closer test before its replacement is trusted.

The module's threads, suspend and resume, and the `/proc` files are not run at all.
