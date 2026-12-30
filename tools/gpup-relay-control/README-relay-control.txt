test1-relay-control: does vslop's GPU-P relay carry valid work?
(docs/GPUP_PLAN.md, section "test1-relay-control")

Save your work first: a bad submission can reset the display driver.

WHAT IT DOES
gpup-relay-control.exe draws a small known picture with Direct3D 11 on
the NVIDIA GPU (a 64x64 colour clear and two triangles), reads it back and
checks every pixel. It runs it:
  --direct           unmodified: the baseline, must say PASS
  --relay=GROUP      with the program's own D3DKMT calls (those of d3d11,
                     dxgi and NVIDIA's user-mode driver) sent through
                     vslop's GPU-P relay code inside the same process.
                     GROUP: none (hooks only), adapter, device, alloc,
                     sync, submit; each includes the ones before it.
No virtual machine, no driver installed, nothing changed on the system.
Nothing is replayed; the relay stops forwarding submissions after a
device-removed answer.

HOW TO RUN
1. Put these files in one folder: gpup-relay-control.exe,
   run-relay-control.cmd, trace-start.cmd, trace-stop.cmd.
2. Open an administrator command prompt there (for the DxgKrnl ETW
   trace, as in test83; without administrator rights the runs still go
   ahead, untraced) and run:
     run-relay-control.cmd
   With more than one NVIDIA adapter, or another one: add
   --adapter=HI:LO (the LUID as the program lists it) or --name=TEXT.
3. It runs direct, then relay none, adapter, device, alloc, sync,
   submit, each printing its RESULT line. It stops early if the direct
   run fails or a step removes the device (the screen may flash).
   One run by hand: gpup-relay-control.exe --relay=device --log=x.log
   Controls (by hand): --qai-passthrough=48 sends those adapter queries
   to the host directly; --escpid=on keeps the relay's escape
   process-id rewrite (run 1's behaviour; off by default since run 2).

WHAT TO SEND BACK
- relay-logs\summary.txt (the RESULT, RELAY, SUBMIT, FIRST-REFUSED-GROUP
  lines of every step)
- relay-logs\*.log and relay-logs\*.out
- if traced: the *-submit.csv files and dxgkrnl-events.txt next to the
  script (the .etl files only if asked; they are large)
Mask your user name in any path first (for example C:\Users\NAME ->
C:\Users\USER) in the CSV and log files.

EXIT CODES
0 PASS, 1 wrong pixels, 2 could not run (no adapter, relay did not
start), 3 the device was removed.
