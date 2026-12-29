# GPU-PV setup: the host's driver in the guest

GPU-PV is in development (docs/GPUP_PLAN.md): it is off unless
`VSLOP_DEBUG=gpup` is set, and it does not yet give the guest a working
GPU. This page is the one manual step a Windows guest needs, the same as
for Hyper-V GPU partitioning: the guest runs the host's own display driver
(NVIDIA's, AMD's), so the driver's files must be in the guest where
Windows looks for them. vslop installs no driver of its own and copies
nothing by itself.

## Where the guest looks

A GPU-PV guest loads the vendor's user-mode and kernel-mode driver files
from `C:\Windows\System32\HostDriverStore\FileRepository\<package>`, where
`<package>` is the folder of the host's driver package in
`C:\Windows\System32\DriverStore\FileRepository` (for NVIDIA something like
`nv_dispsig.inf_amd64_0123456789abcdef`). A few files the package puts
directly in `System32` (for NVIDIA `nvapi64.dll` and others) go to the
guest's `System32`.

vslop logs the package it found for the adapter that backs the vGPU:

    gpup: host adapter 2: user-mode driver "C:\Windows\System32\DriverStore\FileRepository\<package>\..." [0x00000000], driver store folder "<package>"

## The steps

1. On the host, run `tools\gpup-driverstore.ps1` (read-only):

       powershell -ExecutionPolicy Bypass -File tools\gpup-driverstore.ps1 -Name "RTX 3080" -ShareDir D:\vslop-share -GuestShare Z:

   `-ShareDir` is the folder you give the guest with `-share`,
   `-GuestShare` where the guest sees it. The script prints the adapter,
   its driver, the package folder and two lists of commands. It copies
   nothing.
2. Run the host commands it printed: they copy the package folder and the
   extra `System32` files into the share.
3. In the guest, as administrator, run the guest commands it printed:
   they copy from the share into `C:\Windows\System32\HostDriverStore\FileRepository`
   and `C:\Windows\System32`.
4. Restart the guest.

After a driver update on the host, do it again: the package folder name
changes with each driver version.

## Not done yet

- Whether vrd checks these files at the point where it stops now
  (GETINTERNALADAPTERINFO, "stage 5") is not known; the driver store copy
  mode field is a guess (`VSLOP_GPUP_COPY`).
- Copying automatically (through the guest agent) once the protocol works.
- The script finds the files outside the DriverStore from the names in the
  package's .inf (present in System32 or SysWOW64); a WMI query of the
  driver's files took minutes on the owner's host.
