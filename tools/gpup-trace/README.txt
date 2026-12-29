vslop GPU-P: host traces of GPU submissions (vslop and WSL2)

Why: every submission vslop forwards is refused by the host with
STATUS_INVALID_PARAMETER. The likely cause is dxgkrnl's check that the
private data size is at most the context's DmaBufferPrivateDataSize,
which NVIDIA's driver may set smaller for an ordinary process (vslop)
than for a Hyper-V VM process (WSL2). docs/GPUP_PLAN.md, "test77".

Steps, in one administrator Command Prompt in this folder:

1. vslop:
     trace-start.cmd vslop
     (run the vslop GPU-P round)
     trace-stop.cmd vslop
   Optional, for the two numbers of the refusal: while vslop still
   runs, Task Manager > Details > right-click "System" > "Create live
   kernel memory dump file" > "Full live kernel dump", then
     powershell -ExecutionPolicy Bypass -File wdlog-find.ps1
2. WSL2 (vslop stopped):
     trace-start.cmd wsl2
     (in WSL: sh wsl-gpu-test.sh; with the dxgdump2 kernel it also
     writes dxgdump-submit.txt, see tools/gpup-wsl-kernel/README.txt)
     trace-stop.cmd wsl2

Files written here: vslop-submit.etl/.csv, wsl2-submit.etl/.csv,
dxgkrnl-events.txt (the provider's event layouts), wdlog-hits.txt.

What we read from them:
- The DxgKrnl function events (105 start / 106 stop, with the function
  name) show whether NVIDIA's DdiValidateSubmitCommand and
  DdiSubmitCommandVirtual run: for WSL2 they should; for vslop, if they
  do not, dxgkrnl refused the submission before the driver.
- The context and device events, read with dxgkrnl-events.txt, may
  carry each context's DMA buffer sizes; WSL2's against vslop's.
- wdlog-hits.txt: the size check writes the private data size and the
  context's limit only to the watchdog's in-memory log (not ETW), so
  only a kernel dump has them.
