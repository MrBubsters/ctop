# ktop — htop-style CPU / memory / process / GPU dashboard

A small terminal dashboard for headless Linux servers, written in C and named as a nod to its inspiration, htop. CPU, memory and process meters like htop, plus a GPU panel that appears only when the machine has a GPU.

- **Light.** One thread of its own, no curses, no child processes. It reads `/proc` and `/sys` directly and only sends the screen cells that changed, which keeps ssh traffic low.
- **CPU:** a meter for every core, an overall average, load average, task count and package temperature.
- **Memory:** RAM split into used / buffers / cache (same accounting as htop), plus swap.
- **Processes:** PID, user, state, CPU%, MEM%, resident size, CPU time and command line. Sort by CPU or memory and scroll. (View only: no kill, search or tree.)
- **GPU:** utilization, VRAM, temperature, fan, clock and power. NVIDIA through the driver's `libnvidia-ml`, loaded at run time and only if the driver is present; AMD through `amdgpu` sysfs. GPU processes are listed for NVIDIA.
- **History graphs** for CPU, each GPU and memory.

## Build and install

Needs only a C compiler, `make` and the libc headers. No NVIDIA headers, no ncurses.

```bash
make                  # ./ktop, about 60 KB
sudo make install     # /usr/local/bin/ktop (sudo make uninstall removes it)
make static           # ./ktop-static: self-contained, smallest memory use, no NVIDIA support
make test             # unit tests under AddressSanitizer and UBSan
```

## Resource use

Measured on a Ryzen 7 2700X (16 threads, about 490 tasks) with an RTX 2070 SUPER, 140x50 terminal, 1 s refresh, with a benchmark loading the machine. Figures are medians of three 20 s runs. CPU is the share of one core.

| Run | CPU | Resident memory | Private memory |
| --- | --- | --- | --- |
| `htop` 3.4.1 (no GPU readings) | 1.3% | 5.5 MB | 2.3 MB |
| `ktop` (NVIDIA GPU) | 1.2% | 22.8 MB | 16.5 MB |
| `ktop --no-gpu` | 0.6% | 2.3 MB | 0.34 MB |
| `ktop --no-gpu --no-procs` | under 0.1% | 2.2 MB | 0.26 MB |
| `ktop-static` (no NVIDIA support) | 0.6% | 1.2 MB | 1.2 MB |

Without the NVIDIA panel, `ktop` uses less than half the resident memory of `htop`. With it, `ktop` uses about four times as much. `htop` also does much more than `ktop`, including killing, searching, filtering and tree view, and it sent less terminal output in this test (about 1.5 KB/s against 2.6 to 3.4 KB/s with the process list shown).

The extra memory with an NVIDIA GPU comes from NVIDIA's own library. Most of it is allocated when NVML initialises. NVML also loads `libcuda` (about 4 MB of the resident figure) and starts a driver thread. A machine without the NVIDIA driver never loads it.

## Keys

| Key | Action |
| --- | --- |
| `h` `F1` `?` | Help and color legend |
| `b` `F2` | Bar style: htop `||||` or solid blocks |
| `g` `F3` | Show or hide the history graphs |
| `t` `F4` | Show or hide the process list (hidden means `/proc` is not scanned) |
| `P` / `M` | Sort processes by CPU / memory |
| arrows, `j` `k`, `PgUp` `PgDn`, `Home` `End` | Scroll the process list |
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
