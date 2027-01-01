# media.ko

What the SDK v2.1.0 `media.ko` of the GK7102C-A answers to, as a plan for replacing it.
The video input is written, `vi.c`; the rest is still the SDK's, so there is no open
`media.ko` to load yet.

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

`vi.c` has the sensors, the input's settings, and the `s` and `i` ioctls. Linked into the
SDK's `media.ko` in the place of its own, OpenIPC's GK7102C-A image streams on the QEMU
model: both H.264 streams, the JPEG and the overlays. No camera has run it.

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

## Testing a replacement

`tests/test_media.py` runs two builds side by side against a model of the camera
(`tests/machine.py`) and compares what reaches the user, the registers, the sensor and the
DSP. Either build can be the SDK's with single parts replaced: `media.ko+vi.o`.
`tests/streamer.txt` is the streamer's start, recorded on the QEMU model. Replayed
against the SDK's module it gives the DSP the same 49 commands in the same order as there.

`tests/test_vi.py` calls the video input's functions directly, with random arguments and a
made-up sensor. Of 90 copies of `vi.o` with one instruction changed, short runs of the two
tests catch 73. Most of the other 17 do the same as before, such as a mask over bits that are
0 already. Not looked at: what the interrupt handlers return, and choosing another sensor
while the camera runs. The tests did not notice when `video_sync` was missing; the QEMU model
did.

How much `test_media.py` notices in the SDK's module: of 120 copies of the SDK's module, each with one branch, store or
constant changed in code the start reaches, it catches 83. 10 of the other 37 are in the
setup of the preview (`SYS_Enable_Preview` and what `SYS_Ioctl` and it call), the rest spread
over the encoder's time stamps, the video output and the message handling. Whether those
changes have no effect or the test does not look where they do is not known: the preview
needs a closer test before its replacement is trusted.

The module's threads, suspend and resume, and the `/proc` files are not run at all.
