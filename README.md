# sysdash — htop-style CPU / memory / process / GPU dashboard

A small terminal dashboard for headless Linux servers, written in C. CPU, memory and process meters like htop, plus a GPU panel that appears only when the machine has a GPU.

- **Light.** One thread of its own, no curses, no child processes. It reads `/proc` and `/sys` directly and only sends the screen cells that changed, which keeps ssh traffic low.
- **CPU:** a meter for every core, an overall average, load average, task count and package temperature.
- **Memory:** RAM split into used / buffers / cache (same accounting as htop), plus swap.
- **Processes:** PID, user, state, CPU%, MEM%, resident size, CPU time and command line. Sort by CPU or memory and scroll. (View only: no kill, search or tree.)
- **GPU:** utilization, VRAM, temperature, fan, clock and power. NVIDIA through the driver's `libnvidia-ml`, loaded at run time and only if the driver is present; AMD through `amdgpu` sysfs. GPU processes are listed for NVIDIA.
- **History graphs** for CPU, each GPU and memory.

## Build and install

Needs only a C compiler, `make` and the libc headers. No NVIDIA headers, no ncurses.

```bash
make                  # ./sysdash, about 60 KB
sudo make install     # /usr/local/bin/sysdash
make static           # ./sysdash-static: self-contained, smallest memory use, no NVIDIA support
make test             # unit tests under AddressSanitizer and UBSan
```

## Resource use

Measured on a Ryzen 7 2700X (16 threads, about 490 tasks) with an RTX 2070 SUPER, 140x50 terminal, 1 s refresh. CPU is the share of one core.

| Run | CPU | Resident memory | Private memory |
| --- | --- | --- | --- |
| `sysdash` (NVIDIA GPU) | 1.5% | 22.9 MB | 17 MB |
| `sysdash --no-gpu` | 0.6% | 2.3 MB | 0.34 MB |
| `sysdash --no-gpu --no-procs` | under 0.1% | 2.2 MB | 0.26 MB |
| `sysdash-static` | 0.6% | 1.2 MB | 1.2 MB |
| earlier Python version (for comparison) | 5.7% | 22.3 MB, plus ~23 MB for each `nvidia-smi` it spawns | 13 MB |

With an NVIDIA GPU, nearly all the memory is NVIDIA's own library: initialising it loads `libcuda` and starts a driver thread. A machine without the NVIDIA driver never loads it.

## Keys

| Key | Action |
| --- | --- |
| `h` `F1` `?` | Help and color legend |
| `b` `F2` | Bar style: htop `||||` or solid blocks |
| `g` `F3` | Show or hide the history graphs |
| `t` `F4` | Show or hide the process list (hidden means `/proc` is not scanned) |
| `P` / `M` | Sort processes by CPU / memory |
| arrows, `j` `k`, `PgUp` `PgDn`, `Home` | Scroll the process list |
| `+` / `-` | Change the refresh delay |
| `space` | Pause or resume |
| `q` `F10` `Esc` | Quit |

## Options

```
-d, --delay SEC   refresh interval (default 1.0, minimum 0.2)
--blocks          start with solid block bars
--no-graphs       hide the history graphs
--no-procs        no process list (lowest CPU use)
--no-gpu          skip GPU detection (lowest memory use)
-m, --sort-mem    sort processes by memory
--no-color        disable colors (NO_COLOR is honoured too)
--ascii           plain ASCII glyphs (automatic on non-UTF-8 locales)
--once            print one snapshot and exit (useful over ssh or in scripts)
```

GPUs are read on the same thread as the screen, so a hung GPU driver would stall the display; `--no-gpu` avoids the driver altogether. Non-ASCII characters in process, user and host names are shown as `?`.
