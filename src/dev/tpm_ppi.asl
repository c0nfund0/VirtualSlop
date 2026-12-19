/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tpm_ppi.asl - the TPM's physical presence interface (PPI 1.3) and memory
 * clear (MOR) _DSM, as an SSDT. Source of src/tpm_ppi_aml.h, which
 * tools/make_tpm_ppi.sh regenerates with iasl (do not edit that by hand;
 * tests/test_tpm_ppi.sh checks the two match and runs the methods in
 * acpiexec).
 *
 * The same interface QEMU gives OVMF and the OS: a 400h-byte area at
 * FED45000h (dev_tpm.h, kept across resets) that the firmware and this
 * _DSM share. The firmware learns the address from fw_cfg etc/tpm/config,
 * fills FUNC[] with what each operation needs, and carries out a pending
 * request (PPRQ) at the next boot, writing the result to LPPR/PPRP.
 * The OS (Windows' tpm.sys, Linux's tpm_ppi) only talks to this _DSM;
 * without it Windows logs TPM event 15 (STATUS_OBJECT_NAME_NOT_FOUND) and
 * Get-Tpm fails with 0x80284001.
 *
 * Layout of the area (OVMF's QEMU_TPM_PPI, packed):
 *   000h FUNC[256]  per operation: 0 not implemented, 1 BIOS only,
 *                   2 blocked, 3 allowed with user confirmation,
 *                   4 allowed without
 *   100h PPIN 8   101h PPIP 32   105h PPRP 32   109h PPRQ 32
 *   10Dh PPRM 32  111h LPPR 32   115h FRET 32   119h RES1[40h]
 *   159h next_step 8   15Ah MOVV 8 (memory clear requested)
 */
DefinitionBlock ("", "SSDT", 2, "VSLOP ", "TPMPPI", 1)
{
    External (\_SB.TPM_, DeviceObj)

    Scope (\_SB.TPM_)
    {
        OperationRegion (TPP2, SystemMemory, 0xFED45100, 0x5A)
        Field (TPP2, AnyAcc, NoLock, Preserve)
        {
            PPIN, 8,
            PPIP, 32,
            PPRP, 32,
            PPRQ, 32,
            PPRM, 32,
            LPPR, 32
        }
        OperationRegion (TPP3, SystemMemory, 0xFED4515A, 0x01)
        Field (TPP3, ByteAcc, NoLock, Preserve)
        {
            MOVV, 8
        }

        /* FUNC[Arg0]: what operation Arg0 needs (0: unknown operation) */
        Method (TPFN, 1, Serialized)
        {
            If (LGreaterEqual (Arg0, 0x100))
            {
                Return (Zero)
            }
            OperationRegion (TPP1, SystemMemory, Add (0xFED45000, Arg0), One)
            Field (TPP1, ByteAcc, NoLock, Preserve)
            {
                TPPF, 8
            }
            Return (And (TPPF, 0x07))
        }

        Name (TPM2, Package (0x02) { Zero, Zero })
        Name (TPM3, Package (0x03) { Zero, Zero, Zero })

        Method (_DSM, 4, Serialized)
        {
            /* TCG Physical Presence Interface 1.3 */
            If (LEqual (Arg0, ToUUID ("3dddfaa6-361b-4eb4-a424-8d10089d1653")))
            {
                If (LEqual (Arg2, Zero))            /* supported functions: 0-8 */
                {
                    Return (Buffer (0x02) { 0xFF, 0x01 })
                }
                If (LEqual (Arg2, One))             /* interface version */
                {
                    Return ("1.3")
                }
                If (LEqual (Arg2, 0x02))            /* submit a request (old form) */
                {
                    Store (DerefOf (Index (Arg3, Zero)), Local0)
                    Store (TPFN (Local0), Local1)
                    If (LEqual (Local1, Zero))
                    {
                        Return (One)                /* not implemented */
                    }
                    Store (Local0, PPRQ)
                    Store (Zero, PPRM)
                    Return (Zero)
                }
                If (LEqual (Arg2, 0x03))            /* the pending request */
                {
                    If (LEqual (Arg1, One))
                    {
                        Store (PPRQ, Index (TPM2, One))
                        Return (TPM2)
                    }
                    Store (PPRQ, Index (TPM3, One))
                    Store (PPRM, Index (TPM3, 0x02))
                    Return (TPM3)
                }
                If (LEqual (Arg2, 0x04))            /* what carries it out: a reboot */
                {
                    Return (0x02)
                }
                If (LEqual (Arg2, 0x05))            /* the last request and its result */
                {
                    Store (LPPR, Index (TPM3, One))
                    Store (PPRP, Index (TPM3, 0x02))
                    Return (TPM3)
                }
                If (LEqual (Arg2, 0x06))            /* preferred language: not implemented */
                {
                    Return (0x03)
                }
                If (LEqual (Arg2, 0x07))            /* submit a request, with a parameter */
                {
                    Store (DerefOf (Index (Arg3, Zero)), Local0)
                    Store (TPFN (Local0), Local1)
                    If (LEqual (Local1, Zero))
                    {
                        Return (One)                /* not implemented */
                    }
                    If (LLess (Local1, 0x03))
                    {
                        Return (0x03)               /* firmware only, or blocked by its settings */
                    }
                    Store (Local0, PPRQ)
                    Store (Zero, PPRM)
                    If (LEqual (Arg1, 0x02))
                    {
                        Store (DerefOf (Index (Arg3, One)), PPRM)
                    }
                    Return (Zero)
                }
                If (LEqual (Arg2, 0x08))            /* what an operation would need */
                {
                    Return (TPFN (DerefOf (Index (Arg3, Zero))))
                }
                Return (Buffer (One) { 0x00 })
            }
            /* TCG Platform Reset Attack Mitigation (memory clear on reset) */
            If (LEqual (Arg0, ToUUID ("376054ed-cc13-4675-901c-4756d7f2d45d")))
            {
                If (LEqual (Arg2, Zero))            /* supported functions: 0-1 */
                {
                    Return (Buffer (One) { 0x03 })
                }
                If (LEqual (Arg2, One))
                {
                    Store (DerefOf (Index (Arg3, Zero)), MOVV)
                    Return (Zero)
                }
            }
            Return (Buffer (One) { 0x00 })
        }
    }
}
