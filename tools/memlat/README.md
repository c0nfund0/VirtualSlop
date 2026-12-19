# memlat - is it address translation?

`memlat` measures memory latency by pointer chasing: each load's address
is the value the previous load returned, so the CPU cannot overlap them and
the time per load is the full latency. It exists to answer one question
about slow memory-bound code in a vslop guest (2026-12-19: 7-Zip's
decompression ran at 56-59% of the host per thread, compression at 85-92%):
is the cost the second level of address translation, or something else?

## Build

    make memlat          # build/memlat (static, Linux) and build/memlat.exe (MinGW)

One C file, no dependencies. The Linux binary is static, so it runs from a
test initramfs (`tests/make_initrd.py OUT.gz BUSYBOX bin/memlat=build/memlat`)
as well as in any distribution.

## Run

    memlat [--min KB] [--max MB] [--cpu N] [--reps N] [--loads N] [--csv] [--quick]
    memlat --hugepages     (Linux: the buffer in transparent huge pages)
    memlat.exe --large     (Windows: the buffer in large pages; needs the
                            "Lock pages in memory" right)

Defaults: working sets 16 KB to 1024 MB in 2x steps, CPU 0, median of 5
runs of 4M loads each (`--quick`: 3 runs of 1M). In a guest, keep `--max`
below its RAM. Close other programs; on a laptop, plug in.

Output, one row per working set, ns per load:

    memlat: ns per dependent load, median of 5; CPU 0; buffer 1024 MB, pages 4 KB (...)
     working set       line       page
           16 KB       0.84       0.84
           ...
    sequential read: 44.1 GB/s over 1024 MB (best of 5)

- **line**: pages in random order, all 64 cache lines of a page (in random
  order) before the next page. One TLB miss per 64 loads: this column is
  the caches and DRAM, with translation mostly out of the picture.
- **page**: one cache line per 4 KB page, pages in random order. Every load
  is on a new page. The data touched is only 1/64 of the working set (1 GB
  of working set = 16 MB of lines, which fits a big L3), so beyond the
  TLB's reach this column is mostly **translation**: TLB misses and page
  walks.
- **sequential read**: bandwidth over the whole buffer (needs `--max` well
  above the L3 size to be DRAM bandwidth).

The guest's own page size: on Linux the buffer is `MADV_NOHUGEPAGE` (4 KB
pages, even where THP is "always") unless `--hugepages`; the header line
says how much the kernel actually made huge. On Windows `--large` uses
`MEM_LARGE_PAGES` and refuses (saying why) when it cannot.

## How to read it

Under a hypervisor a TLB miss walks the guest's page tables, and each step
of that walk is itself a guest-physical address the hypervisor's tables
(EPT/NPT, "SLAT") translate: up to 24 memory references instead of 4. What
the TLB covers depends on page size: Zen 4's L2 TLB has about 3072 entries,
so 12 MB with 4 KB pages and about 6 GB with 2 MB pages. A TLB entry for a
guest page is only as large as the smaller of the guest's page and the
host's (SLAT) page that backs it.

Compare the **page** column of two runs, row by row (guest / host ratio):

- **Translation is the cause** if the ratio is near 1 for small working
  sets and **rises past ~12 MB** (beyond the 4 KB TLB reach), and the rise
  shrinks or goes away when either side's pages are made 2 MB.
- **Translation is not the cause** if the ratio is **flat** across working
  sets (the guest is uniformly slower: a busy host, CPU frequency, another
  VM on the same cores), or if the **line** column shows the same ratio as
  the **page** column.

The matrix that isolates it (same machine, idle, same CPU):

| run | guest pages | vslop's guest RAM | what it shows |
|---|---|---|---|
| host | 4 KB (default) / `--large` | - | the baseline; and the hardware's own 4 KB vs 2 MB difference |
| guest A | 4 KB (default) | `-mem-pages small` | today: both levels 4 KB |
| guest B | 4 KB | `-mem-pages large` | host level 2 MB: the nested walk gets shorter, TLB entries stay 4 KB |
| guest C | `--hugepages` / `--large` | `-mem-pages large` | both 2 MB: TLB entries 2 MB; should approach the host's `--large` run |
| guest D | `--hugepages` / `--large` | `-mem-pages small` | guest 2 MB on host 4 KB: the TLB still holds 4 KB pieces |

If B and C are close to A, the hypervisor did not map vslop's large pages
with 2 MB SLAT entries (on WHP that is not documented either way; this is
how to find out). If C approaches the host run and A does not, translation
explains the gap and `-mem-pages large` (plus large pages inside the
guest, e.g. Linux THP) is the fix.

Numbers from a development machine that is itself a VM (vslop's Linux box
runs under VirtualBox or vslop) are indicative only: there are three
translation levels there.
