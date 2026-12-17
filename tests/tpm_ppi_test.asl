/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * tpm_ppi_test.asl - a DSDT for running src/tpm_ppi.asl's _DSM in
 * acpiexec (tests/test_tpm_ppi.sh): the device it extends, the PPI area as
 * the firmware would fill it, and TST_, which calls _DSM the way an OS
 * does and returns 0 when every answer is right, else the number of the
 * first wrong one.
 */
DefinitionBlock ("", "DSDT", 2, "VSLOP ", "PPITEST", 1)
{
    External (\_SB.TPM_._DSM, MethodObj)    /* from the SSDT under test */

    Scope (\_SB)
    {
        Device (TPM_)
        {
            Name (_HID, "MSFT0101")
        }
    }

    /* the whole area, as OVMF sees it */
    OperationRegion (AREA, SystemMemory, 0xFED45000, 0x400)
    Field (AREA, ByteAcc, NoLock, Preserve)
    {
        F000, 8,                 /* FUNC[0] */
        Offset (0x05), F005, 8,  /* FUNC[5]: Clear */
        Offset (0x16), F022, 8,  /* FUNC[22]: set PCR banks */
        Offset (0x17), F023, 8,
        Offset (0x105), RPRP, 32,
        Offset (0x109), RPRQ, 32,
        Offset (0x10D), RPRM, 32,
        Offset (0x111), RLPR, 32,
        Offset (0x15A), RMOV, 8
    }

    Method (TST_, 0, Serialized)
    {
        Store (0x04, F000)       /* 0: allowed without confirmation */
        Store (0x03, F005)       /* Clear: allowed with confirmation */
        Store (0x01, F022)       /* firmware only */
        Store (0x02, F023)       /* blocked */
        Store (0x09, RLPR)       /* the firmware's report of the last request */
        Store (0x05, RPRP)
        Name (U, Buffer (0x10) {})
        Store (ToUUID ("3dddfaa6-361b-4eb4-a424-8d10089d1653"), U)
        Name (M, Buffer (0x10) {})
        Store (ToUUID ("376054ed-cc13-4675-901c-4756d7f2d45d"), M)

        Store (\_SB.TPM_._DSM (U, One, Zero, Package (0) {}), Local0)
        If (LOr (LNotEqual (DerefOf (Index (Local0, Zero)), 0xFF), LNotEqual (DerefOf (Index (Local0, One)), One))) { Return (1) }
        Store (\_SB.TPM_._DSM (U, One, One, Package (0) {}), Local0)
        If (LNotEqual (Local0, "1.3")) { Return (2) }
        /* submit Clear (5): accepted, pending */
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x07, Package (1) { 0x05 }), Zero)) { Return (3) }
        If (LOr (LNotEqual (RPRQ, 0x05), LNotEqual (RPRM, Zero))) { Return (4) }
        Store (\_SB.TPM_._DSM (U, 0x02, 0x03, Package (0) {}), Local0)
        If (LOr (LNotEqual (DerefOf (Index (Local0, One)), 0x05), LNotEqual (DerefOf (Index (Local0, 0x02)), Zero))) { Return (5) }
        Store (\_SB.TPM_._DSM (U, One, 0x03, Package (0) {}), Local0)
        If (LNotEqual (DerefOf (Index (Local0, One)), 0x05)) { Return (6) }
        /* an unknown operation, a firmware-only one, a blocked one */
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x07, Package (1) { 0x30 }), One)) { Return (7) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x07, Package (1) { 0x16 }), 0x03)) { Return (8) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x07, Package (1) { 0x17 }), 0x03)) { Return (9) }
        If (LNotEqual (RPRQ, 0x05)) { Return (10) }                   /* still the accepted one */
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x07, Package (1) { 0x1000 }), One)) { Return (11) }
        /* with a parameter (revision 2): PCR banks are firmware-only here, so use 0 */
        If (LNotEqual (\_SB.TPM_._DSM (U, 0x02, 0x07, Package (2) { Zero, 0x1234 }), Zero)) { Return (12) }
        If (LOr (LNotEqual (RPRQ, Zero), LNotEqual (RPRM, 0x1234))) { Return (13) }
        /* the old submit (function 2) */
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x02, Package (1) { 0x05 }), Zero)) { Return (14) }
        If (LOr (LNotEqual (RPRQ, 0x05), LNotEqual (RPRM, Zero))) { Return (15) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x02, Package (1) { 0x30 }), One)) { Return (16) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x04, Package (0) {}), 0x02)) { Return (17) }
        Store (\_SB.TPM_._DSM (U, One, 0x05, Package (0) {}), Local0)
        If (LOr (LNotEqual (DerefOf (Index (Local0, One)), 0x09), LNotEqual (DerefOf (Index (Local0, 0x02)), 0x05))) { Return (18) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x06, Package (0) {}), 0x03)) { Return (19) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x08, Package (1) { 0x05 }), 0x03)) { Return (20) }
        If (LNotEqual (\_SB.TPM_._DSM (U, One, 0x08, Package (1) { 0x30 }), Zero)) { Return (21) }
        /* memory clear */
        Store (\_SB.TPM_._DSM (M, One, Zero, Package (0) {}), Local0)
        If (LNotEqual (DerefOf (Index (Local0, Zero)), 0x03)) { Return (22) }
        If (LNotEqual (\_SB.TPM_._DSM (M, One, One, Package (1) { One }), Zero)) { Return (23) }
        If (LNotEqual (RMOV, One)) { Return (24) }
        /* an unknown UUID */
        Store (\_SB.TPM_._DSM (ToUUID ("00000000-0000-0000-0000-000000000001"), One, Zero, Package (0) {}), Local0)
        If (LNotEqual (DerefOf (Index (Local0, Zero)), Zero)) { Return (25) }
        Return (Zero)
    }
}
