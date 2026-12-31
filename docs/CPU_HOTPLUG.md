# A running VM's CPUs: what guests and hosts allow

Read 2026-12-31, for `cpu limit` and `cpu count` (docs/CONTROL_API.md
"CPUs"; how to use them: docs/USAGE.md "Changing the CPUs while the VM
runs"). What could not be verified is said so.

## Conclusion

- **CPU limit** (how much host time the VM gets): does not depend on the
  guest, Windows 11 included, because the guest takes no part in it.
- **CPU count**: Linux guests only, and only in a VM started with room for
  it (`max-cpus`). Windows never gives a CPU back while it runs, and
  Microsoft documents adding one for Windows Server only.

## Guests

**Windows.** Microsoft's "Introduction to Dynamic Hardware Partitioning"
(Windows driver documentation, updated 2025-03): processors can be hot
added from Windows Server 2008 on (x64); "The operating system does not
support hot remove operations". Its table has Windows Server versions
only; an older TechNet page (cc755084) limits it to the Datacenter edition
for Server 2008. Not found: a Microsoft page that says in so many words
that Windows 11 (or any client Windows) refuses an added processor, or an
edition table for Server 2022 and 2025. vslop's texts say that Windows
takes an added CPU only at its next start. Windows 11 also uses at most
two processor sockets, and `max-cpus` makes every CPU a socket (below):
do not set it for Windows guests.

**Linux.** `CONFIG_HOTPLUG_CPU` and `CONFIG_ACPI_HOTPLUG_CPU`, on in
Alpine's and Ubuntu's kernels (their configs read). From the kernel's
sources:

- ACPI: an `ACPI0007` device per CPU with `_STA`, `_MAT`, `_EJ0`, and an
  event that notifies it.
- Newer kernels (seen in 6.12.117) count a MADT entry that is not enabled
  as "may come later" only when its "online capable" flag is set and the
  FADT says ACPI 6.3 or later.
- 6.9 to 6.19 ignore a CPU added to a package (socket) that is already
  there, unless they know the hypervisor. So with `max-cpus` each CPU is
  a package of its own.
- An added CPU is offline until something switches it on: `echo 1 >
  /sys/devices/system/cpu/cpuN/online`, or a udev rule. (That Ubuntu's own
  rule does so only on Hyper-V and Xen is from memory, not checked.)
- CPU 0 cannot be removed. The guest refuses a removal when it cannot
  switch the CPU off.

## Hosts: the limit

- **Windows Hypervisor Platform**: there are cap, weight and reserve
  properties, but a partition's processor properties can only be set
  before `WHvSetupPartition`; the list of those that may change later does
  not have them. Hyper-V's scheduler documentation says caps, weights and
  reserves do not work with the root scheduler, the only one on client
  Windows since 10 1803. So no cap of the hypervisor's.
- **A job object's CPU rate** (what `-cpu-limit` was until 0.7) can change
  live, but stops every thread of vslop, also those that hold the device
  lock, draw the window and answer the control port.
- **KVM**: cgroups need a group delegated to the user.
- So vslop holds its guest CPUs' threads back itself, the same on both
  (src/core/cpu_throttle.h).

## Hosts: the count

WHP and KVM both want the most CPUs known before the first runs. Added
CPUs come from that room. KVM cannot destroy a CPU: a removed one is kept
without a thread and set back to its power-on state when it is added
again; on WHP it is deleted and made anew.

**Windows hosts: off.** Making and deleting a WHP virtual processor while
others run has never been tried, so `-max-cpus` is ignored there with a
note. To try it: in PowerShell `$env:VSLOP_DEBUG = 'cpuhp'`, then from it
`vslop -config VM\vm.cfg -max-cpus 4 -control 5555,token=SECRET12` with a
Linux VM of 2 CPUs, and `cpu count 4`, `cpu count 1`, `cpu count 3` while
the guest works; in the guest `nproc`, and `dmesg | grep -i -E
'tsc|clocksource'` must not say that the TSC is unstable. console.log has a
"cpuhp:" line per CPU with its TSC's distance from CPU 0's.

## HCS

Microsoft documents three processor settings that `HcsModifyComputeSystem`
changes on a running VM: `CpuGroup`, `IdledProcessors` and
`CpuFrequencyPowerCap`. No path that changes the number of processors was
found. The schema's `ProcessorLimits` (`Limit`, `Weight`, `Reservation`,
since 2.4) is "Used when modifying processor scheduling limits of a virtual
machine", and Microsoft's hcsshim sends it to
`VirtualMachine/ComputeTopology/Processor/Limits`. The unit of `Limit` was
not found; 100000 = all of the VM's CPUs in full (Hyper-V's WMI unit, from
memory) is assumed. With the root scheduler (above) it may be accepted and
do nothing.

`hcs_doc_cpu_limit()` writes that request; nothing sends it, and the engine
says "not yet". To try it: an elevated PowerShell, one HCS VM running with
a busy guest (`hcsdiag list` shows its ID). Not run by anyone yet:

    Add-Type -Namespace V -Name Hcs -MemberDefinition @'
    [DllImport("computecore.dll", CharSet=CharSet.Unicode)] public static extern int HcsOpenComputeSystem(string id, uint access, out IntPtr sys);
    [DllImport("computecore.dll")] public static extern IntPtr HcsCreateOperation(IntPtr ctx, IntPtr cb);
    [DllImport("computecore.dll", CharSet=CharSet.Unicode)] public static extern int HcsModifyComputeSystem(IntPtr sys, IntPtr op, string doc, IntPtr identity);
    [DllImport("computecore.dll", CharSet=CharSet.Unicode)] public static extern int HcsWaitForOperationResult(IntPtr op, uint ms, out IntPtr result);
    '@
    function Limit($id, $limit) {
      $s = [IntPtr]::Zero; $r = [IntPtr]::Zero
      'open   0x{0:X8}' -f [V.Hcs]::HcsOpenComputeSystem($id, 0x10000000, [ref]$s)
      $op = [V.Hcs]::HcsCreateOperation([IntPtr]::Zero, [IntPtr]::Zero)
      $doc = '{"ResourcePath":"VirtualMachine/ComputeTopology/Processor/Limits","RequestType":"Update","Settings":{"Limit":' + $limit + '}}'
      'modify 0x{0:X8}' -f [V.Hcs]::HcsModifyComputeSystem($s, $op, $doc, [IntPtr]::Zero)
      'result 0x{0:X8}' -f [V.Hcs]::HcsWaitForOperationResult($op, 10000, [ref]$r)
      if ($r -ne [IntPtr]::Zero) { [Runtime.InteropServices.Marshal]::PtrToStringUni($r) }
    }
    Limit 'THE-VM-ID' 25000      # a quarter
    Limit 'THE-VM-ID' 100000     # all again

(Take the four leading spaces off when pasting: the closing `'@` must start
its line.) Watch the host's CPU use in Task Manager for ten seconds after
each. Three zeros and a use that falls to about a quarter: it works, and
the capability can be turned on. Three zeros and no change: accepted
without effect, as the root scheduler would. Anything else: the text says
why.
