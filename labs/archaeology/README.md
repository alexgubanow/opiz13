# Archaeology

Frozen code from OPiZ13 v1, kept as it was. It has real bugs, and each one becomes a
"find the bug" lab with the fix in the lab's answer file. Don't fix them here.

| Folder | What it was |
| --- | --- |
| `driver-v1/` | The v1 out-of-tree kernel module (`opiz13.ko`): a character device with one working ioctl (3V3 rail), a busy-waiting tone thread, and direct H616 register access |

Bugs to turn into labs (from the v2 plan):

- `buzzer.c`: `softToneCreate` passes `&pin` (the address of a stack argument) to a kthread that outlives it.
- `buzzer.c`: `softToneStop` drives BUZZ1 and BUZZ2 low, not the pin it stopped; the tone loop busy-waits in `udelay` for up to 500 ms per half cycle.
- `gpio.c`: the `kmalloc` result is not NULL-checked, a claimed pin leaks on failure, and the pin list has no lock.
- `pwr.c`: the init flag is never set, so `pinMode` runs on every call.

More come from the old userspace repos (`oled_linux`, `opiz2_webface`) once they are archived.
