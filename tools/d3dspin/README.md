# d3dspin - does Direct3D work in the guest, and how fast?

`d3dspin.exe` runs inside a Windows guest. It lists the DXGI adapters,
renders a spinning cube with Direct3D 11 on one of them, checks once a
second that the GPU drew the expected pixels, and prints frames per second.
It is for bringing up GPU paravirtualization: one run tells whether the
guest's driver renders at all, on which adapter, and at what rate.

## Build

    make d3dspin         # build/d3dspin.exe (MinGW-w64 cross build)

One C file; it needs only what Windows 10 and 11 ship (`d3d11.dll`,
`dxgi.dll`, `d3dcompiler_47.dll`, which compiles the two small shaders at
start).

## Run

    d3dspin [-adapter N] [-seconds N] [-novsync] [-headless] [-list] [-present MODE] [-heavy N] [-nocheck] [-quiet]

| Option | Meaning |
|---|---|
| `-adapter N` | render on adapter N of the list (default: the first that is not software or the Microsoft Basic Render Driver) |
| `-seconds N` | stop after N seconds and print a summary; without it, run until the window is closed (or Esc) |
| `-novsync` | present without waiting for the vertical blank, to see the maximum rate (uses tearing when the system supports it) |
| `-headless` | no window: render into an offscreen texture. Use it when the guest's display path is broken but the render adapter may work |
| `-list` | list the adapters and exit |
| `-present MODE` | where the present fallback chain starts: `flip` (default), `sequential`, `discard`, `gdi` |
| `-heavy N` | also draw N thousand small cubes each frame (N 1-1000, one instanced draw), so the GPU's time dominates the frame instead of the per-frame overhead |
| `-nocheck` | skip the once-a-second pixel read-back. In an HCS GPU-P guest the read-back sometimes took ~100 ms, which showed as slow frames exactly 1 s apart |
| `-quiet` | no per-second line and no title updates; the slow frames are listed after the run, so nothing is written while it runs |

### Presenting on another adapter's display

A GPU-P vGPU is a render-only adapter: the window lives on another
display (Hyper-V's synthetic video in an HCS VM). There DXGI may refuse a
flip-model swap chain (seen: `CreateSwapChainForHwnd` E_INVALIDARG with
flip discard). d3dspin then tries, in order:

1. flip discard (2 buffers, tearing if allowed);
2. flip sequential (2 buffers);
3. discard, the blt model (1 buffer);
4. GDI: render offscreen on the chosen adapter, read the frame back, and
   draw it into the window with `SetDIBitsToDevice`.

A mode whose `Present` fails also falls to the next. The swap chain is
made by the chosen adapter's own factory (its parent). The log names the
mode (`present: ...`) and the summary repeats it. The fps and the pixel
check work the same in every mode; in GDI mode the fps include the
read-back.

For an unattended run: `d3dspin -seconds 10` (window) or
`d3dspin -headless -seconds 10`, then read the exit code and `d3dspin.log`.

## Output

Everything goes to stdout and is appended to `d3dspin.log` next to the
exe (one `---- d3dspin run <date>` header per run).

    DXGI adapters:
      [0] NVIDIA GeForce RTX 3080  vendor 10de device 2206 subsys ... rev a1
          dedicated video 10018 MB, dedicated system 0 MB, shared system 8191 MB
          LUID 00000000:0000d1a2
      [1] Microsoft Basic Render Driver  vendor 1414 device 008c ...  (software / Basic Render)
    using adapter [0] NVIDIA GeForce RTX 3080
    feature level 11_1
    swap chain: flip discard, 2 buffers, tearing supported
    rendering, vsync on; pixels checked once a second
      1 s     60.0 fps   16.67 ms avg   17.10 ms worst  NVIDIA GeForce RTX 3080
      ...
    summary: NVIDIA GeForce RTX 3080, flip discard, vsync, heavy 0: 10 s, 600 frames, average 60.0 fps, min 59.8, max 60.1 (per-second), 0 frames over 50 ms (0 of them with the pixel check)

(The values above are an illustration of the format, not a measurement.)

- The adapter list shows what the guest's DXGI sees. With GPU-P working,
  the host GPU appears with its own vendor and device id; if only the
  Basic Render Driver (or a display-only adapter) is listed, the GPU is not
  reaching the guest.
- `feature level` is what the driver granted (11_1 or 11_0 for a real
  GPU).
- One line per second: frames in that second, average and worst frame
  time. The window title shows the same line. With vsync, a healthy path
  holds the monitor rate (60 fps); a lower rate or a large "worst" means
  frames are late. With `-novsync` the number is the rendering plus
  presentation rate.
- Each second the program copies two pixels back to the CPU: the top-left
  corner must be that frame's background colour, the centre must be the
  cube (all channels at least 0.40). Passing it proves the GPU executed the
  draw, not just that calls returned.
- The summary's average is all frames over the whole run; min and max are
  over the per-second figures. It also counts the frames over 50 ms.
- Every frame that takes over 50 ms (from the end of one frame to the end
  of the next; the first frame is skipped) gets a line
  `slow frame: 104.2 ms at 18:02:11.250, 1.001 s after the previous one`
  (at most 500 lines a run). When the pixel check ran in that frame the
  line adds `; the pixel check in it took X ms`, and the summary counts
  those frames separately. Every line also says when the frame began
  relative to the per-second line (`began X ms after the per-second
  line`; with `-quiet`, the per-second mark that was not printed): near 0
  means the stall follows d3dspin's own once-a-second work. A steady "after the previous one" means a
  periodic stall (a timer, a host-side poll); scattered values mean
  contention.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | ran to the end (or the window was closed) |
| 1 | bad command line |
| 2 | an API call failed; the line before says which call and its HRESULT |
| 3 | no hardware adapter, or `-adapter N` does not exist |
| 4 | a call did not return within its limit (5 s for Present, Map, ResizeBuffers; 30 s for creating the device or swap chain): the driver or display path is stuck. The process is terminated, so the log ends at the `FAIL` line |
| 5 | the GPU did not finish a frame or the pixel readback within 5 s |
| 6 | the pixels read back are wrong; the line says what was read and what was expected |
| 7 | the device was removed or reset; the line gives the removal reason HRESULT |

## Limits

- Wine (6.0) cannot run it: its D3DCompile does not compile Shader
  Model 4. Only real Windows tests it.
