# media.ko

What `media.ko` of the GK7102C-A and the GK7101 answers to, how ours differs from the SDK v2.1.0 one, and
how the two were compared.

`/dev/gk_video` takes 250 ioctls in twelve groups (`tools/ioctl-map.py media.ko` lists
them). OpenIPC's streamer used 56 of them in a start with two H.264 streams, a JPEG one
and overlays.

| Type | For | The SDK's has | Ours | Used by the streamer |
|---|---|---|---|---|
| `v` | system: state, preview, channels | 37 | `sys.c`, but for those below | `80047652` `40047654` `80047670` `40047673` `80047674` `4004767b` `00007681` `40047683` `80047684` `c0047686` `40047687` `4004768c` `4004768d` `4004768f` `c0047690` |
| `s` | sensor | 31 | `vi.c` | `80047301` `80047302` `40047303` `80047303` `40047304` `80047304` `80047305` `40047307` `40047308` `4004730b` `80047315` `40047316` `80047319` `8004731a` |
| `i` | the sensor's input | 5 | `vi.c` | `80046920` `40046921` |
| `e` | encoder | 54 | `venc.c`, but for those below | `40016518` `40046528` `c004652a` `40046533` `80046537` `40046538` `4004653c` `4004653d` `c004653e` `4004653f` `c0046540` `40046541` `40046542` |
| `p` | image processing | 43 | `image.c` | `40047000` `80047001` `40047008` `4004700a` `4004700b` `40047018` `4004701a` |
| `o` | overlays | 3 | `overlay.c`, without `c0046f02` | `40046f00` |
| `m` | memory maps | 18 | `main.c`, but for those below | `80046d00` `80046d04` `80046d05` `80046d10` |
| `d` | decoder | 19 | no | none |
| `P` | privacy masks | 4 | no | none |
| `a` | still capture | 12 | only `8004610b`, where something moves: `sys.c` | none; on a GK7101 `8004610b` |
| `$` `#` | video output | 24 | no | none |

An ioctl that is not there gives `-ENOIOCTLCMD`, as an unknown one does in the SDK's.

Left out because neither libadi nor libimage of the SDK has a function that uses them:

- `v`: `40047607` `40047647` `40047661` `40047665` `40047671` `40047675` `400476a1` `400476a5`
  `80047603` `80047650` `80047653` `80047672` `80047676` `800476a3`
- `e`: `654b` `40046500` `40046501` `c0046501` `40046514` `40046515` `40046516` `80046514`
  `40046534` `40046536` `4004654a` `4004654c` `40016546` `4004655a` `4004655c` `8004655b`
  `4004656f` `8004650e` `8004650f` `80046547` `400465d3`
- `m`: `80046d01` `80046d20` `6d28`

Needed next to it: our `hal.ko`, which has to have loaded the DSP firmware (`fw_key`), and
the SDK's `sensor.ko`. `/dev/gk_fw` tells of the firmware and no longer loads it.

## Seen in the SDK's module

- `ISP_Ioctl` copies some tables from the user with `memcpy`, not `copy_from_user`: a
  bad pointer there is an oops.
- Some replies carry kernel stack past the end of a name.
- It takes a mutex in a tasklet, and leaves a timer running when it is unloaded.
- Unloading it while the camera has run is an oops a moment later, because of that timer.
- Random arguments crash it in about four of ten test rounds. Ours refuses them.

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

The DSP needs the overlay memory, 1 MiB, in one piece. If Linux has none, which the SDK's
`media.ko` does not survive, ours takes it from the encoder's buffer: that is 2 MiB outside of
Linux's memory, and then 1 MiB. `dmesg` says so.

Left out: `c0046f02`, which picks the overlay for the video output, and the option to keep the
noise reduction out of the areas of an overlay, which needs the privacy masks. OpenIPC's
streamer does not turn it on.

## System

`sys.c` starts and stops the DSP's preview, has the four channels that the sensor's picture is
scaled to, digital zoom and lens correction, and gets the DSP's interrupt.

Different on purpose:

- A wait for the DSP ends after 5 s with an error. The SDK's waits for ever, in a process that
  cannot be killed, and everybody after it waits for its lock.
- When the DSP says that it was asked for too much, a work item stops the video. The SDK's has
  a thread for that.
- Channels for a display and HD-SDI are refused, as there is no video output.
- Refused, where the SDK's goes on with it: channel types above 2, a width without a height, and a
  grid for the lens correction that the DSP does not have.
- The lens correction's second table is cleared for a sensor of up to 1280 pixels. The SDK's
  leaves the last one in it.
- On unloading the DSP is stopped before its buffers are freed.
- `76a6`, which waits for a picture to be read out, sleeps instead of spinning.

## Encoder

`venc.c` has the four streams, H.264 or MJPEG, and the ring in which the DSP tells of pictures.

Different on purpose:

- The SDK's has a table for the QP that belongs to a bit rate and a picture size. Ours has a
  formula, which is within 1 of it, or 3 for 352x288 and smaller from 6 Mbit/s. It matters for
  the modes 1 to 3 of `40046538`, where it is a limit for the QP.
- The time of a picture follows the sensor's rate after that was changed, and so do the ticks in
  `c0046540`. The SDK's keeps the rate it started with. At 12.5 and 23.976 pictures a second the
  SDK's has the ticks wrong, ours has 7200 and 3753.
- The areas of interest are four pieces of 128 KiB and not one of 512 KiB. The user sees one.
- The distance of P pictures cannot change while the stream runs (`-EBUSY`): the interrupt
  divides by it.
- CAVLC, which the SDK's encodes on the ARM, is refused at the start.
- A DSP that does not answer a start or a stop within 5 s is reset, and the next start boots it
  again. Without a picture from the sensor it is silent and takes no commands, so nothing else
  brings it back; the SDK's waits for ever. That was done on a camera: a start given up after
  0.3 s, and the next one had its picture, three times out of three.
- An I picture every 256 is every 255 for a stream that runs, as it is at the start. The SDK's
  sends the DSP a 0.
- A reader of pictures that is waiting when the streams stop goes on waiting, and gets the
  first picture after the next start.
- Stream types above 2 and channels above 3 are refused when they are set.

## The GK7101

It is the same `media.ko` in the SDK, which asks the chip's number. For a GK7101:

- the register that chooses the sensor's 12 bit or 16 bit input is left alone, and so is that of
  the DSP's filter for noise reduction in time;
- one field of the DSP's system setup is 0 and not 1;
- digital zoom has one table for a wide picture, not one for each half;
- the image settings are those of the older chips.

Its libimage is another one, which asks with `8004610b` where the DSP saw something move in each
picture, and gives it back as a map for the noise reduction (command `0x2136`). Without an answer
it never turns that on, and nothing says so: the picture is noisy and takes many times the bits.

Its DSP starts once per boot. Held in reset and started again, after its firmware has run, some of
the cores' threads never start; fresh firmware and the DSP's other reset registers do not
help. When the SDK's modules are unloaded the camera resets itself. Ours do not reset the DSP: they
leave it running and idle when they are unloaded, and the memory that it knows, some 1.7 MiB, stays
where it is; the next ones, also another `hal.ko`, find that through the DSP's header and go on as
after a stop of the streamer.

After a start without a picture from the sensor the DSP waits for one. The next start, with a sensor
that works, first has it stop that, and then goes on. What needs a reboot, and the log says so at
the next start: a sensor that dies in the middle of a picture, upon which the firmware stops for
good, and a DSP that an older version of these modules has left in reset.

`devmem` cannot read this chip's registers: the bus refuses user space.

## Testing

### Against the SDK's

`tests/test_media.py` runs the SDK's `media.ko` and ours side by side against a model of the
camera (`tests/machine.py`), with the same `hal.ko` and the SDK's `sensor.ko`, and compares
after every call what reaches the user, the registers, the sensor and the DSP. A round starts
as the streamer does (`tests/streamer.txt`, recorded on the QEMU model), with other sizes,
channels, rates and sensors, and goes on with random calls, frames and suspends.
Some 300 seeds of three rounds gave the same, and 30 of four as a GK7101 (`CHIP=GK7101`). What ours refuses and the SDK's does not
(`refused()` there) is left out, and the rounds in which the SDK's crashes end there.

`tests/test_vi.py` calls the video input's functions directly, with random arguments and a
made-up sensor. `tests/test_image.py` gives every image setting its tables, lets the statistics
arrive, and changes the state and the sensor on the way; the memory written back for the DSP
is compared too.

How much they notice: of 80 copies of our `media.ko`, each with one branch, store or constant
changed, short runs of the three tests caught 56. The other 24 were looked at. Some showed
that the tests did not use channels 2 and 3, set a format, or read a setting back, which they
do now. Of the rest most do the same as before, such as one more cache line written back; not
covered are `/dev/gk_fw` and refusals that need a picture wider than 2560 or channels without
any memory.

### On the QEMU model

OpenIPC's GK7102C-A image runs with it, also with a kernel that checks for
sleeping in atomic context: both H.264 streams decode, the JPEG and the overlays are right,
the streamer can be stopped and started again, and `media.ko` be unloaded and loaded again. The
start gives the DSP the same 49 commands in the same order as with the SDK's.

The model's DSP is a stand-in that encodes pictures of its own. It takes the commands, but would
not notice a wrong one.

### On a camera

A GK7102C-A with a MIS2003, 1920x1080 at 15 pictures a second, 36 MiB for Linux, and OpenIPC's
streamer. The SDK's modules and ours ran in turns on it, with the same settings:

| | SDK's | ours |
|---|---|---|
| pictures a second, both H.264 streams | 15 | 15 |
| 1920x1080, 2 Mbit/s at most, kbit/s used | 139..144 | 145..224 |
| 640x360, 0.5 Mbit/s at most, kbit/s used | 177..182 | 173..186 |
| CPU busy, both streams read | 25..30 % | 24..27 % |
| exposure and gain | at their limits | the same values |

The scene was dark there, and the lower limit for the QP decided the bit rate. Ours is 1 lower
for that size and rate, hence the first line.

Of a lit room, one after the other from the same place, the snapshots look the same:

| | SDK's | ours |
|---|---|---|
| mean red, green, blue | 89.3 85.5 85.0 | 89.9 85.7 85.5 |
| detail, the mean second difference | 13.87 | 13.80 |
| 1920x1080, kbit/s used | 1560 | 1707 |
| 640x360, kbit/s used | 645 | 703 |

- 15 minutes: 13502 pictures in 900 s, all of them decode, and the free memory stays the same.
- The streamer stopped and started 5 times; then all modules unloaded, loaded and started again.
- All modules unloaded and loaded again 12 times in a row, 9 of them after a `SIGKILL` of the
  streamer. An earlier version hung there: the DSP says that it is idle while its input still takes the
  rest of a picture, and after a reset in that time no start gets a picture until the chip is reset.
- The time, a text and the logo are in their places in both streams and in the JPEG.
- With no free piece of 1 MiB, as in OpenIPC/firmware#3468, the SDK's `media.ko` fails to load
  and ours streams: 2 + 0.5 Mbit/s, and 4 + 1 Mbit/s at a constant rate, without a bad picture.
  The streamer was also stopped and started twice in that state.
- At 10 + 4 Mbit/s the CPU is at its limit and the streams break, with the SDK's modules too.
- Our `hal.ko` and `hw_crypto.ko` stream with the SDK's `media.ko`, too.

The kernel there was older than OpenIPC's GPIO code for this chip (OpenIPC/linux#491) and lacked
four functions. A small module supplied them, and the pads were set by hand: both for the SDK's
modules and for ours.

#### GK7101

With an AR0237, 1920x1080 and 432x360, at 25 and 15 pictures a second. The SDK's modules and ours,
each after a reboot, with the same settings, of a still room with the lens far out of focus:

| | SDK's | ours |
|---|---|---|
| pictures in 15 s, both streams | 373, 225 | 375, 226 |
| 1920x1080, kbit/s used | 214 | 211 |
| 432x360, kbit/s used | 95 | 93 |
| mean red, green, blue of the snapshot | 127 119 106 | 126 118 106 |

- 5 minutes: 7481 and 4496 pictures, all of them decode, 14 of 14 snapshots came, and the free
  memory stays the same.
- The streamer stopped and started 10 times, 3 of them after a `SIGKILL`: 2.6 to 3.0 s each.
- Mirrored, flipped, at 20 pictures a second, and with the time in the picture.
- `media.ko`, and in every second round `hal.ko` and the rest too, unloaded and loaded again 36 times,
  a third of them after a `SIGKILL` of the streamer: two streams in 2.6 s each time. The 5 minutes
  and the 10 restarts above were repeated after 20 of these: 7478 and 4498 pictures, all decode.
- The sensor held in reset before a start: that start fails, and the next one streams, also with
  `media.ko` loaded anew in between.
- The sensor held in reset while the streams run: the firmware gives up, and the log asks for a reboot.

Its kernel lacked four functions too, and the same small module supplied them.

### Not tested

- A sensor that dies while the streams run, on a GK7102C-A: on the model only.
- A sharp picture, and one with much motion in it, on a GK7101.
- Daylight, and the exposure and white balance loop while the light changes.
- Suspend and resume of the whole camera, fields from an interlaced sensor, and B pictures: the
  commands are compared, no picture was made.
- The statistics' locking against an interrupt in the middle of it.
