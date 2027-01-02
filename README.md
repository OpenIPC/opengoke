# OpenGoke

Open kernel modules for Goke GK710x IP camera SoCs, to replace the SDK's
binary ones one at a time, for [OpenIPC](https://openipc.org/).

Two cameras have streamed with all three modules, one with a GK7102C-A, whose picture is
the same as with the SDK's, and one with a GK7101: see [docs/media.md](docs/media.md#on-a-camera).

## What is here

`kernel/gk710x`, for Linux 3.4.43 and the SDK v2.1.0 modules, which are the same for the
GK7102C-A and the GK7101:

| Module | Replaces | Does |
|---|---|---|
| `hal.ko` | `hal.ko` | DSP boot, command queue, interrupt and log; loads the DSP firmware |
| `hw_crypto.ko` | `hw_crypto.ko` | the DES/AES block, which the SDK's `media.ko` links against |
| `media.ko` | `media.ko` | `/dev/gk_video`: the sensor's input, image processing, overlays, H.264 and MJPEG streams |

`audio.ko`, `sensor.ko` and the DSP firmware are still the SDK's. Functions keep
the names and arguments that the SDK's modules expect. Our `hal.ko` and
`hw_crypto.ko` also work with the SDK's `media.ko`; ours needs our `hal.ko`.
Video output, decoder, still capture and privacy masks are not in our
`media.ko`: see [docs/media.md](docs/media.md).

## DSP firmware

The SDK's `media.ko` needs contiguous buffers of 1 MiB and 512 KiB to unpack
the firmware, which a camera with 36 MiB for Linux often does not have once it has
run for a while
([OpenIPC/firmware#3468](https://github.com/OpenIPC/firmware/issues/3468)).
Our `hal.ko` unpacks it a page at a time when it is inserted, and our `media.ko` needs no
piece of more than 128 KiB:

```sh
insmod hal.ko fw_key=$(cat /path/to/key)
```

The firmware is encrypted. Its key is the vendor's and is not in this
repository; `tools/fw-key.py media.ko gk_fw.bin` reads it from the SDK's
module. The SDK has a file for each chip, `gk_fw_7102c_a.bin` and `gk_fw_710x.bin` for these
two, and one key. Without `fw_key`, or if the file does not load, the SDK's `media.ko`
loads the firmware as before, and ours has none.

## Trying it on a camera

`tools/try.sh` runs the modules on a GK7102C-A camera with OpenIPC for
one boot, with nothing flashed: `sh try.sh arm` next to the modules, reboot,
`sh try.sh report`. The boot after that has the camera's own modules again.
Have a serial console at hand.

## Build

```sh
make -C kernel/gk710x KDIR=<built 3.4.43 tree> ARCH=arm CROSS_COMPILE=<prefix>
```

## Tests

They need the SDK's modules, and `unicorn`, `pyelftools` and `pycryptodome`.

```sh
python3 tests/test_hal.py <SDK>/hal.ko kernel/gk710x/hal.ko [seed [steps]]
python3 tests/test_hw_crypto.py <SDK>/hw_crypto.ko kernel/gk710x/hw_crypto.ko
```

How `media.ko` is tested is in [docs/media.md](docs/media.md).

`hal.ko` and `hw_crypto.ko` run under Unicorn with the same calls, register values and DSP
messages, chosen at random. Every register access, everything the DSP would
read from memory and every result has to be the same.

On the QEMU model, OpenIPC's GK7102C-A image streams with all three modules, also with
memory so fragmented that the SDK's loader fails, and the firmware in the DSP's
memory is the same as the file decrypted on a PC. The model decrypts for real,
but it does not run the firmware.

## Provenance

Written from how the SDK's modules behave, which was found by disassembling
them and by running them. No code of theirs is here. The table of DSP commands
in `cmd.c` was measured: one bit of the input set at a time. Register names are
from the GPL kernel's headers where it has them, and made up here where not.

Differences from the SDK's modules, on purpose:

- the firmware loader above, which also cleans the cache behind what it writes;
- no `/dev/crypto`: nothing could load a key through it, and nothing opened it;
- `/dev/gk_log` reads the DSP's log ring directly, without a thread and a copy;
- an interrupt does not set the timer anew that hands the DSP its commands. An idle DSP
  interrupts every 4 ms and that timer takes 8, so with the SDK's a second start of the video
  waits until an interrupt happens to be late: 3 to 10 s on a camera, and about 0.6 s with ours;
- a DSP that takes no commands for 5 s holds nobody up any more: they are dropped until it does,
  and `HAL_DSP_Stop()` lets our `media.ko` boot it again. The SDK's waits for ever;
- a crypto block that never answers is an error and not a hang.
