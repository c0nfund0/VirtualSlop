#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# dxgdump.py KSRC - applies the "dxgdump" trace patch to dxgkrnl in a
# WSL2-Linux-Kernel tree (Microsoft's GPL-2.0 source). Not part of vslop:
# it changes only the kernel tree given, for the GPU-PV bench
# (tests/gpup_linux_bench.sh) and the WSL2 dump kernel (README.txt here).
# Kernel command line knobs (built in, so "dxgkrnl." prefix):
#   dxgkrnl.trace=1        dxgkrnl's DXG_TRACE() lines to the kernel log
#   dxgkrnl.dump=N         hex dumps left (default 200): each sent message
#                          (first 128 bytes) and each host completion (whole)
#   dxgkrnl.dump_ifver=V   offer interface version V to the host (config
#                          0xD0 and OPENADAPTER) instead of 40; Linux's own
#                          message layouts stay at 40, so only for a dump
#   dxgkrnl.dump_sel=1     dump only CREATECONTEXTVIRTUAL, SUBMITCOMMAND,
#                          CREATEHWQUEUE and SUBMITCOMMANDTOHWQUEUE, whole
#                          (up to 4096 bytes), with the reply of the sync ones
#   dxgkrnl.dump_sum=N     one-line summaries left (default 5000) of each
#                          CREATECONTEXTVIRTUAL and submission (sizes, flags)
# Also: the DXGK config area 0xC0..0xFF before and after negotiation, the
# VMBus offer of each dxgkrnl channel, OPENADAPTER and
# GETINTERNALADAPTERINFO decoded. Idempotent (marker "dxgdump").
import sys
k = sys.argv[1].rstrip("/") + "/drivers/hv/dxgkrnl/"

def edit(name, pairs):
    p = k + name
    s = open(p).read()
    if "dxgdump" in s:
        return
    for old, new in pairs:
        if old not in s:
            sys.exit("dxgdump.py: %s: text not found: %r" % (name, old[:60]))
        s = s.replace(old, new, 1)
    open(p, "w").write(s)

# undo the older bench-only DXG_TRACE patch, if there
p = k + "dxgkrnl.h"
s = open(p).read()
old_bench = ('/* vslop bench: traces to the console */\n'
             '#define DXG_TRACE(fmt, ...) pr_info("dxgk: %s: " fmt "\\n", __func__, ##__VA_ARGS__)\n'
             '#define DXG_TRACE_UNUSED(...)')
if old_bench in s:
    open(p, "w").write(s.replace(old_bench, "#define DXG_TRACE(...)"))

edit("dxgkrnl.h", [
    ("#else\n\n#define DXG_TRACE(...)",
     "#else\n\n/* dxgdump: traces with dxgkrnl.trace=1 */\n"
     "#define DXG_TRACE(fmt, ...) do { if (dxgk_trace) pr_info(\"dxgk: %s: \" fmt \"\\n\", __func__, ##__VA_ARGS__); } while (0)"),
    ("void signal_host_cpu_event(struct dxghostevent *eventhdr);",
     "void signal_host_cpu_event(struct dxghostevent *eventhdr);\n"
     "/* dxgdump */\nextern int dxgk_trace, dxgk_dump, dxgk_dump_ifver;\n"
     "void dxgdump_hex(const char *what, const void *p, u32 n);\n"
     "void dxgdump_wstr(const char *what, const u16 *w, u32 n);"),
])

edit("dxgmodule.c", [
    ('#include "dxgsyncfile.h"\n',
     '#include "dxgsyncfile.h"\n\n'
     '/* dxgdump: see the kernel command line knobs in tools/gpup-wsl-kernel/dxgdump.py (vslop) */\n'
     'int dxgk_trace;\nmodule_param_named(trace, dxgk_trace, int, 0644);\n'
     'int dxgk_dump = 200;\nmodule_param_named(dump, dxgk_dump, int, 0644);\n'
     'int dxgk_dump_ifver;\nmodule_param_named(dump_ifver, dxgk_dump_ifver, int, 0444);\n'
     'static void dxgdump_cfg(struct pci_dev *dev, const char *when)\n{\n'
     '\tu32 v[16];\n\tint i;\n\n'
     '\tfor (i = 0; i < 16; i++)\n\t\tif (pci_read_config_dword(dev, 0xC0 + 4 * i, &v[i]))\n\t\t\tv[i] = 0xDEADBEEF;\n'
     '\tpr_info("dxgdump: config 0xC0..0xFF %s: %08x %08x %08x %08x | %08x %08x %08x %08x\\n", when,\n'
     '\t\tv[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);\n'
     '\tpr_info("dxgdump: config 0xE0..0xFF %s: %08x %08x %08x %08x %08x %08x %08x %08x\\n", when,\n'
     '\t\tv[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);\n'
     '\tpr_info("dxgdump: pci %04x:%04x subsys %04x:%04x rev %02x class %06x\\n", dev->vendor, dev->device,\n'
     '\t\tdev->subsystem_vendor, dev->subsystem_device, dev->revision, dev->class);\n}\n'),
    ("\tmutex_lock(&dxgglobal->device_mutex);\n\n\tif (dxgglobal->vmbus_ver == 0)  {",
     "\tmutex_lock(&dxgglobal->device_mutex);\n\tdxgdump_cfg(dev, \"at probe\");\n\n\tif (dxgglobal->vmbus_ver == 0)  {"),
    ("\t\tret = pci_write_config_dword(dev, DXGK_VMBUS_VERSION_OFFSET,\n\t\t\t\t\tDXGK_VMBUS_INTERFACE_VERSION);",
     "\t\tret = pci_write_config_dword(dev, DXGK_VMBUS_VERSION_OFFSET,\n\t\t\t\t\tdxgk_dump_ifver ? dxgk_dump_ifver : DXGK_VMBUS_INTERFACE_VERSION);\n"
     "\t\tpr_info(\"dxgdump: host interface version %u, wrote %u\\n\", vmbus_interface_ver,\n"
     "\t\t\tdxgk_dump_ifver ? dxgk_dump_ifver : DXGK_VMBUS_INTERFACE_VERSION);"),
    ('\tDXG_TRACE("Adapter channel: %pUb", &guid);',
     '\tdxgdump_cfg(dev, "after negotiation");\n'
     '\tpr_info("dxgdump: adapter channel %pUb, version %d, vGPU LUID %x:%x\\n", &guid, dxgglobal->vmbus_ver, vgpu_luid.b, vgpu_luid.a);\n'
     '\tDXG_TRACE("Adapter channel: %pUb", &guid);'),
    ("\tmutex_lock(&dxgglobal->device_mutex);\n\n\tif (guid_equal(&hdev->dev_type, &dxg_vmbus_id_table[0].guid)) {",
     "\tmutex_lock(&dxgglobal->device_mutex);\n"
     "\tpr_info(\"dxgdump: offer type %pUb instance %pUb relid %u flags 0x%x mmio %u MB sub %u monitor %u/%u dedicated %u conn %u\\n\",\n"
     "\t\t&hdev->channel->offermsg.offer.if_type, &hdev->channel->offermsg.offer.if_instance,\n"
     "\t\thdev->channel->offermsg.child_relid, hdev->channel->offermsg.offer.chn_flags,\n"
     "\t\thdev->channel->offermsg.offer.mmio_megabytes, hdev->channel->offermsg.offer.sub_channel_index,\n"
     "\t\thdev->channel->offermsg.monitorid, hdev->channel->offermsg.monitor_allocated,\n"
     "\t\thdev->channel->offermsg.is_dedicated_interrupt, hdev->channel->offermsg.connection_id);\n"
     "\tdxgdump_hex(\"offer\", &hdev->channel->offermsg.offer, sizeof(hdev->channel->offermsg.offer));\n\n"
     "\tif (guid_equal(&hdev->dev_type, &dxg_vmbus_id_table[0].guid)) {"),
])

edit("dxgvmbus.c", [
    ('#include "dxgvmbus.h"\n',
     '#include "dxgvmbus.h"\n\n'
     '/* dxgdump */\nvoid dxgdump_hex(const char *what, const void *p, u32 n)\n{\n'
     '\tif (dxgk_dump <= 0)\n\t\treturn;\n\tdxgk_dump--;\n'
     '\tpr_info("dxgdump: %s: %u bytes\\n", what, n);\n'
     '\tprint_hex_dump(KERN_INFO, "dxgdump:   ", DUMP_PREFIX_OFFSET, 16, 1, p, min_t(u32, n, 4096), true);\n}\n'
     'void dxgdump_wstr(const char *what, const u16 *w, u32 n)\n{\n'
     '\tchar b[264];\n\tu32 i;\n\n'
     '\tfor (i = 0; i < n && i < sizeof(b) - 1 && w[i]; i++)\n'
     '\t\tb[i] = w[i] >= 0x20 && w[i] < 0x7f ? (char)w[i] : \'?\';\n'
     '\tb[i] = 0;\n\tpr_info("dxgdump: %s: \\"%s\\" (%u chars)\\n", what, b, i);\n}\n'),
    ("\tif (packet) {\n\t\tif (packet->buffer_length) {",
     "\t{\n\t\tchar what[96];\n\n"
     "\t\tsnprintf(what, sizeof(what), \"completion on the %s channel, trans %llu, %s %u bytes\",\n"
     "\t\t\tchannel->adapter ? \"vGPU\" : \"global\", desc->trans_id,\n"
     "\t\t\tpacket ? \"expected\" : \"no request,\", packet ? packet->buffer_length : 0);\n"
     "\t\tdxgdump_hex(what, hv_pkt_data(desc), packet_length);\n\t}\n"
     "\tif (packet) {\n\t\tif (packet->buffer_length) {"),
    ("\tpacket->request_id = atomic64_inc_return(&channel->packet_request_id);\n\tinit_completion(&packet->wait);",
     "\tpacket->request_id = atomic64_inc_return(&channel->packet_request_id);\n"
     "\t{\n\t\tchar what[96];\n\n"
     "\t\tsnprintf(what, sizeof(what), \"send on the %s channel, trans %llu, %u bytes, result %u bytes (first 128 shown)\",\n"
     "\t\t\tchannel->adapter ? \"vGPU\" : \"global\", packet->request_id, cmd_size, result_size);\n"
     "\t\tdxgdump_hex(what, command, min_t(u32, cmd_size, 128));\n\t}\n"
     "\tinit_completion(&packet->wait);"),
    ("\tcommand->vmbus_interface_version = dxgglobal->vmbus_ver;",
     "\tcommand->vmbus_interface_version = dxgk_dump_ifver ? dxgk_dump_ifver : dxgglobal->vmbus_ver;"),
    ("\tret = ntstatus2int(result.status);\n\tadapter->host_handle = result.host_adapter_handle;",
     "\tpr_info(\"dxgdump: OPENADAPTER: handle 0x%x status 0x%x version %u last compatible %u (sent %u)\\n\",\n"
     "\t\tresult.host_adapter_handle.v, result.status.v, result.vmbus_interface_version,\n"
     "\t\tresult.vmbus_last_compatible_interface_version, command->vmbus_interface_version);\n"
     "\tret = ntstatus2int(result.status);\n\tadapter->host_handle = result.host_adapter_handle;"),
    ("\tif (ret >= 0) {\n\t\tadapter->host_adapter_luid = result.host_adapter_luid;",
     "\tpr_info(\"dxgdump: GETINTERNALADAPTERINFO: ret %d, asked %u bytes\\n\", ret, result_size);\n"
     "\tif (ret >= 0) {\n\t\tu32 w[4];\n\n\t\tmemcpy(w, &result, sizeof(w));\n"
     "\t\tpr_info(\"dxgdump: GIAI device_types 0x%x copy_mode %u ddi_version 0x%x flags 0x%x (secure %u reset %u vail %u hwsch %u/%u va_backed %u async %u hw_support %u)\\n\",\n"
     "\t\t\tw[0], w[1], w[2], w[3], result.secure_virtual_machine, result.virtual_machine_reset,\n"
     "\t\t\tresult.is_vail_supported, result.hw_sch_enabled, result.hw_sch_capable, result.va_backed_vm,\n"
     "\t\t\tresult.async_msg_enabled, result.hw_support_state);\n"
     "\t\tpr_info(\"dxgdump: GIAI host adapter LUID %x:%x, host vGPU LUID %x:%x\\n\",\n"
     "\t\t\tresult.host_adapter_luid.b, result.host_adapter_luid.a, result.host_vgpu_luid.b, result.host_vgpu_luid.a);\n"
     "\t\tdxgdump_wstr(\"GIAI description\", result.device_description, 80);\n"
     "\t\tdxgdump_wstr(\"GIAI instance id\", result.device_instance_id, WIN_MAX_PATH);\n"
     "\t\tadapter->host_adapter_luid = result.host_adapter_luid;"),
])

# stage 2 (dump_sel, dump_sum): a separate marker, so a tree with stage 1
# only gets it added
def edit2(name, pairs):
    p = k + name
    s = open(p).read()
    if "dxgk_dump_sel" in s:
        return
    for old, new in pairs:
        if s.count(old) != 1:
            sys.exit("dxgdump.py: %s: text not found once: %r" % (name, old[:60]))
        s = s.replace(old, new, 1)
    open(p, "w").write(s)

edit2("dxgkrnl.h", [
    ("extern int dxgk_trace, dxgk_dump, dxgk_dump_ifver;",
     "extern int dxgk_trace, dxgk_dump, dxgk_dump_ifver, dxgk_dump_sel, dxgk_dump_sum;"),
])
A = "module_param_named(dump_ifver, dxgk_dump_ifver, int, 0444);\n"
edit2("dxgmodule.c", [
    (A, A +
     "/* dump_sel=1: dump only CREATECONTEXTVIRTUAL, SUBMITCOMMAND, CREATEHWQUEUE,\n"
     " * SUBMITCOMMANDTOHWQUEUE (whole message and reply); dump_sum: one-line\n"
     " * summaries of submissions, counted apart from dump */\n"
     "int dxgk_dump_sel;\n"
     "module_param_named(dump_sel, dxgk_dump_sel, int, 0644);\n"
     "int dxgk_dump_sum = 5000;\n"
     "module_param_named(dump_sum, dxgk_dump_sum, int, 0644);\n"),
])
W = '\tpr_info("dxgdump: %s: \\"%s\\" (%u chars)\\n", what, b, i);\n}\n'
SYNC = ('\tDXG_TRACE("completion done: %llu %x",\n'
        '\t\tpacket->request_id, packet->status);\n'
        '\tret = packet->status;\n')
ASYNC = ('\tif (channel->adapter) {\n'
         '\t\tDXG_ERR("Async message sent to the adapter channel");\n'
         '\t\treturn -EINVAL;\n'
         '\t}\n')
SUB = ('\tcommand_vgpu_to_host_init2(&command->hdr,\n'
       '\t\t\t\t   DXGK_VMBCOMMAND_SUBMITCOMMAND,\n'
       '\t\t\t\t   process->host_handle);\n'
       '\tcommand->args = *args;\n')
HWQ = ('\tcommand_vgpu_to_host_init2(&command->hdr,\n'
       '\t\t\t\t   DXGK_VMBCOMMAND_SUBMITCOMMANDTOHWQUEUE,\n'
       '\t\t\t\t   process->host_handle);\n'
       '\tcommand->args = *args;\n')
CTX = ('\t/* Input command is returned back as output */\n'
       '\tret = dxgvmb_send_sync_msg(msg.channel, msg.hdr, msg.size,\n'
       '\t\t\t\t   command, cmd_size);\n')
edit2("dxgvmbus.c", [
    (W, W +
     "/* dxgdump: is this one of the messages dump_sel picks? 0 = no, else its command */\n"
     "static u32 dxgdump_pick(const void *command, u32 cmd_size)\n"
     "{\n"
     "\tconst struct dxgkvmb_command_vgpu_to_host *h = command;\n"
     "\n"
     "\tif (!dxgk_dump_sel || cmd_size < sizeof(*h) || h->channel_type != DXGKVMB_VGPU_TO_HOST)\n"
     "\t\treturn 0;\n"
     "\tswitch ((u32)h->command_type) {\n"
     "\tcase DXGK_VMBCOMMAND_CREATECONTEXTVIRTUAL:\n"
     "\tcase DXGK_VMBCOMMAND_SUBMITCOMMAND:\n"
     "\tcase DXGK_VMBCOMMAND_CREATEHWQUEUE:\n"
     "\tcase DXGK_VMBCOMMAND_SUBMITCOMMANDTOHWQUEUE:\n"
     "\t\treturn h->command_type;\n"
     "\t}\n"
     "\treturn 0;\n"
     "}\n"
     "static void dxgdump_picked(const char *how, const void *command, u32 cmd_size)\n"
     "{\n"
     "\tchar what[96];\n"
     "\tu32 c = dxgdump_pick(command, cmd_size);\n"
     "\n"
     "\tif (!c)\n"
     "\t\treturn;\n"
     "\tsnprintf(what, sizeof(what), \"picked vGPU command %u, %s\", c, how);\n"
     "\tdxgdump_hex(what, command, cmd_size);\n"
     "}\n"),
    ("\t\tdxgdump_hex(what, command, min_t(u32, cmd_size, 128));\n\t}",
     "\t\tif (!dxgk_dump_sel)\n"
     "\t\t\tdxgdump_hex(what, command, min_t(u32, cmd_size, 128));\n"
     "\t\tdxgdump_picked(\"sync send\", command, cmd_size);\n\t}"),
    ("\t\tdxgdump_hex(what, hv_pkt_data(desc), packet_length);\n\t}",
     "\t\tif (!dxgk_dump_sel)\n"
     "\t\t\tdxgdump_hex(what, hv_pkt_data(desc), packet_length);\n\t}"),
    (SYNC, SYNC +
     "\tif (dxgdump_pick(command, cmd_size)) {\n"
     "\t\tpr_info(\"dxgdump: picked vGPU command %u: status %d\\n\", dxgdump_pick(command, cmd_size), ret);\n"
     "\t\tif (result && result_size)\n"
     "\t\t\tdxgdump_hex(\"picked reply\", result, result_size);\n"
     "\t}\n"),
    (ASYNC, ASYNC + "\tdxgdump_picked(\"async send (no reply)\", command, cmd_size);\n"),
    (SUB, SUB +
     "\tif (dxgk_dump_sum > 0) {\n"
     "\t\tdxgk_dump_sum--;\n"
     "\t\tpr_info(\"dxgdump: SUBMITCOMMAND ctx 0x%x (+%u) len %u priv %u hist %u primaries %u flags 0x%x async %u\\n\",\n"
     "\t\t\targs->broadcast_context[0].v, args->broadcast_context_count, args->command_length,\n"
     "\t\t\targs->priv_drv_data_size, args->num_history_buffers, args->num_primaries,\n"
     "\t\t\t*(u32 *)&args->flags, dxgglobal->async_msg_enabled ? 1 : 0);\n"
     "\t}\n"),
    (HWQ, HWQ +
     "\tif (dxgk_dump_sum > 0) {\n"
     "\t\tdxgk_dump_sum--;\n"
     "\t\tpr_info(\"dxgdump: SUBMITCOMMANDTOHWQUEUE queue 0x%x len %u priv %u primaries %u\\n\",\n"
     "\t\t\targs->hwqueue.v, args->command_length, args->priv_drv_data_size, args->num_primaries);\n"
     "\t}\n"),
    (CTX, CTX +
     "\tif (dxgk_dump_sum > 0) {\n"
     "\t\tdxgk_dump_sum--;\n"
     "\t\tpr_info(\"dxgdump: CREATECONTEXTVIRTUAL ret %d ctx 0x%x node %u affinity 0x%x flags 0x%x hint %u priv %u\\n\",\n"
     "\t\t\tret, command->context.v, args->node_ordinal, args->engine_affinity,\n"
     "\t\t\t*(u32 *)&args->flags, (u32)args->client_hint, args->priv_drv_data_size);\n"
     "\t}\n"),
])
print("dxgdump.py: patched", k)
