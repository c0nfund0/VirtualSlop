/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Resource IDs shared by src/manager.rc and src/manager_win.c */
#define IDI_APP         1
#define IDD_MAIN        100
#define IDD_NEW         101
#define IDD_SETTINGS    102
#define IDD_LOG         103
#define IDD_PREFS       104
#define IDD_DISK        105
#define IDD_NIC         106
#define IDD_SHARE       107
#define IDD_IMPORT      108
#define IDD_IMPORTCMD   109   /* Import, vslop command line */
#define IDD_UPDATE      120   /* manager_update.h */
#define IDD_SNAPS       111   /* the Snapshots window (manager_snap_win.h) */
#define IDD_SNAPTAKE    112
#define IDD_CAPTS       113   /* the Captures window (manager_capt_win.h) */
#define IDD_CAPTREN     114

/* main window */
#define IDC_LIST        1000
#define IDC_NEW         1001
#define IDC_SETTINGS    1002
#define IDC_START       1003
#define IDC_STOP        1004
#define IDC_RESET       1005
#define IDC_DELETE      1006
#define IDC_IMPORT      1007
#define IDC_FOLDER      1008
#define IDC_LOG         1009
#define IDC_PREFS       1010
#define IDC_STATUS      1011
#define IDC_VIEW        1012
#define IDC_SHUTDOWN    1013
#define IDC_SERVICE     1014
#define IDC_SHOT        1015   /* screenshot of the selected running VM */
#define IDC_REC         1016   /* start/stop recording it */
#define IDC_TOOLBAR     1017
#define IDC_DETAILS     1018
#define IDC_SNAPS       1019   /* toolbar: Snapshots */
#define IDC_CAPTS       1020   /* toolbar: Captures */
#define IDC_PAUSE       1021   /* toolbar: Pause / Resume the selected running VM (0.5) */

/* new VM */
#define IDC_NAME        1100
#define IDC_OS          1101
#define IDC_DISK_NEW    1102
#define IDC_DISK_OLD    1103
#define IDC_DISK_NONE   1104
#define IDC_DISK_GB     1105
#define IDC_DISK_PATH   1106
#define IDC_DISK_BROWSE 1107
#define IDC_DISK_KEEP   1113   /* existing disk: keep in current location (default) */
#define IDC_DISK_MOVE   1114   /* existing disk: move into this VM's folder */
#define IDC_DISK_MOVE_WHY 1115 /* why Move is unavailable (or hidden for a .vbox) */
#define IDC_ISO         1108
#define IDC_ISO_BROWSE  1109
#define IDC_OVMF        1110
#define IDC_OVMF_BROWSE 1111
#define IDC_OVMF_HELP   1112

/* settings */
#define IDC_RAM         1200
#define IDC_CPUS        1201
#define IDC_FIRMWARE    1202
#define IDC_HDA         1203
#define IDC_HDA_BROWSE  1204
#define IDC_CDROM       1205
#define IDC_CD_BROWSE   1206
#define IDC_CD_EJECT    1207
#define IDC_BOOT        1208
#define IDC_NET         1209
#define IDC_USB         1210
#define IDC_TPM         1211
#define IDC_TPMFILE     1212
#define IDC_TPMPROTECT  1293   /* Security: tpm-protect = user (the TPM's state encrypted for this Windows user) */
#define IDC_AGENTFILES  1297   /* Shared folders: agent-files = both (drag and drop, files both ways; off by default) */
#define IDC_AGENTDIR    1298   /* Shared folders: agent-dir, where files from the guest land (empty: the VM's vslop-transfer) */
#define IDC_AGENTDIR_BROWSE 1299
#define IDC_KBD         1213
#define IDC_NESTED      1214
#define IDC_CONTROL     1215
#define IDC_CTL_PORT    1216
#define IDC_CTL_TOKEN   1217
#define IDC_CTL_NEW     1218
#define IDC_SHARES      1219
#define IDC_DBG_STAT    1220
#define IDC_DBG_NET     1221
#define IDC_DBG_KEYS    1222
#define IDC_DBG_INTR    1223
#define IDC_DBG_AHCI    1224
#define IDC_DBG_XHCI    1225
#define IDC_DBG_EXITS   1287   /* Debug: exits (exit times by kind, every 5 s) */
#define IDC_DBG_VPCOUNT 1288   /* Debug: vpcount (the hypervisor's counters per CPU) */
#define IDC_DBG_GPUFLUSH 1289  /* Debug: gpuflush (3D frames to the window: count, delay) */
#define IDC_DBG_BOOT    1292   /* Debug: boot (where a boot spends its time until the OS runs) */
#define IDC_EXTRA       1226
#define IDC_VGA         1227
#define IDC_GPU3D       1246   /* "3D acceleration": gpu3d = on */
#define IDC_MONITORS    1294   /* Display: Monitors 1-4: monitors = N (0.7; absent: 1) */
#define IDC_HOSTKEY     1247   /* "Host key": host-key = ralt, ... (absent: Right Ctrl) */
#define IDC_HEADLESS    1228
#define IDC_UUID        1229
#define IDC_UUID_NEW    1230
#define IDC_TOOLS       1231
#define IDC_TOOLSFILE   1232
#define IDC_TOOLS_BROWSE 1233
#define IDC_CLOSE       1234
#define IDC_NET_HOST    1235
#define IDC_NET_LAN     1236
#define IDC_HDBUS       1237
#define IDC_ONCRASH     1238
#define IDC_VINPUT      1239
#define IDC_AUDIO       1240
#define IDC_MIC         1295   /* Sound: mic = on (off by default: no line) */
#define IDC_MEMPAGES    1241
#define IDC_MEMPAGES_HELP 1242
#define IDC_MENU_ALWAYS 1243
#define IDC_RTC_LOCAL   1244   /* System: rtc = local */
#define IDC_HYPERV      1245   /* System: hyperv = on (or the list vm.cfg had) */
#define IDC_X2APIC      1248   /* System: x2APIC, on by default; unticked: x2apic = off */
#define IDC_PRIORITY    1290   /* System: priority = normal|above|highest|mmcss|high (Automatic: no line) */
#define IDC_CPULIMIT    1291   /* System: cpu-limit = 1..100 (empty: no line) */
#define IDC_CPUMAX      2031   /* System: max-cpus (off: no line, the count is fixed while the VM runs) */
/* settings: the category list and the pages (manager_ui_win.h) */
#define IDC_PAGES       1250
#define IDC_PAGE_TITLE  1251
#define IDC_GEN_NAME    1252
#define IDC_GEN_OS      1253
#define IDC_GEN_NOTE    1254
#define IDC_DISKS       1255
#define IDC_DISK_ADD    1256
#define IDC_DISK_CREATE 1257
#define IDC_CD_ADD      1258
#define IDC_DISK_EDIT   1259
#define IDC_DISK_REMOVE 1260
#define IDC_NICS        1261
#define IDC_NIC_ADD     1262
#define IDC_NIC_EDIT    1263
#define IDC_NIC_REMOVE  1264
#define IDC_SHARELIST   1265
#define IDC_SHARE_ADD   1266
#define IDC_SHARE_EDIT  1267
#define IDC_SHARE_REMOVE 1268
#define IDC_BIOSVARS    1269
#define IDC_KEEPVARS    1249   /* Security: keep UEFI variables between starts (0.6.5) */
#define IDC_BIOSVARS_BROWSE 1270
#define IDC_VNC         1271
#define IDC_VNC_PORT    1272
#define IDC_VNC_ALL     1273
#define IDC_VNC_PW      1274
#define IDC_VNC_PW_BROWSE 1275
#define IDC_USBLIST     1276   /* USB devices page (manager_usb_win.h) */
#define IDC_USB_REMOVE  1277
#define IDC_USB_ATTACH  1278
#define IDC_USB_DETACH  1279
#define IDC_USBHOST     1280
#define IDC_USB_ADD     1281
#define IDC_USB_BIND    1282
#define IDC_USB_REFRESH 1283
#define IDC_USB_INFO    1284
#define IDC_USB_INSTALL 1285   /* winget install --exact --id dorssel.usbipd-win (or the releases page) */
#define IDC_USB_MANUAL  1286   /* the releases page and the steps */
#define IDC_SET_NOTE    2990   /* "Changes take effect at the next start." on every page */
/* labels of the settings pages: 3000 + 100 * page + n (the page they belong to) */
#define IDC_PAGE_LABEL  3000

/* disk, network card, shared folder (small dialogs from the settings pages) */
#define IDC_DSK_FILE    1500
#define IDC_DSK_BROWSE  1501
#define IDC_DSK_SIZE    1502
#define IDC_DSK_SIZE_L  1503
#define IDC_DSK_BUS     1504
#define IDC_DSK_RO      1505
#define IDC_DSK_HELP    1506
#define IDC_NIC_MODEL   1510
#define IDC_NIC_HOST    1511
#define IDC_NIC_NETMODE 1512
#define IDC_NIC_DNSLOG  1513
#define IDC_NIC_DNSHOSTS 1514
#define IDC_NIC_DNSBROWSE 1515
#define IDC_NIC_SINK    1516
#define IDC_NIC_INAME   1517
#define IDC_NIC_IFNAME  1518
#define IDC_NIC_RATEIN  1519
#define IDC_NIC_RATEOUT 1526
#define IDC_SH_TAG      1520
#define IDC_SH_DIR      1521
#define IDC_SH_BROWSE   1522
#define IDC_SH_RO       1523
#define IDC_SH_UID      1524
#define IDC_SH_GID      1525
/* import */
#define IDC_IMP_SUMMARY 1530
#define IDC_IMP_INPLACE 1531
#define IDC_IMP_COPY    1532
#define IDC_IMP_SPACE   1533
#define IDC_IMP_NOTMAPPED 1534
/* import a vslop command line (manager_import.h) */
#define IDC_IC_TEXT     1540
#define IDC_IC_OPEN     1541
#define IDC_IC_NAME     1542
#define IDC_IC_CWD      1543
#define IDC_IC_CWD_B    1544
#define IDC_IC_IMAGES   1545
#define IDC_IC_IMAGES_B 1546
#define IDC_IC_DISKS    1547
#define IDC_IC_DISKS_B  1548
#define IDC_IC_MSGS     1549
#define IDC_IC_RTC      1550
#define IDC_IC_INPLACE  1551
#define IDC_IC_MOVE     1552
#define IDC_IC_COPY     1553
#define IDC_IC_FILES    1554
#define IDC_IC_CFG      1555
#define IDC_IC_CMD      1556
#define IDM_IMPORT_VBOX 1560   /* the Import button's menu */
#define IDM_IMPORT_CMD  1561
#define IDM_IMPORT_OVA  1562   /* Import > Appliance (OVA/OVF)... (0.7.0, manager_ova_win.h) */

/* log */
#define IDC_LOGTEXT     1300

/* preferences */
#define IDC_LIBRARY     1400
#define IDC_LIB_BROWSE  1401
/* Preferences > Updates and the update dialog (manager_update.h) */
#define IDC_UPD_ON      1600
#define IDC_UPD_CHANNEL 1601
#define IDC_UPD_NOW     1602
#define IDC_UPD_STATUS  1603
#define IDC_UPD_HEAD    1604
#define IDC_UPD_NOTES   1605
#define IDC_UPD_OPEN    1606
#define IDC_UPD_SKIP    1607

/* snapshots (manager_snap_win.h) */
#define IDC_SN_TREE     1950
#define IDC_SN_INFO     1951
#define IDC_SN_TAKE     1952
#define IDC_SN_RESTORE  1953
#define IDC_SN_DELETE   1954
#define IDC_SN_REASON   1955
#define IDC_SN_NAME     1956
#define IDC_SN_NOTE     1957
#define IDC_SN_COMBINE  1958

/* captures (manager_capt_win.h) */
#define IDC_CA_LIST     1960
#define IDC_CA_OPEN     1961
#define IDC_CA_RENAME   1962
#define IDC_CA_DELETE   1963
#define IDC_CA_FOLDER   1964
#define IDC_CA_REFRESH  1965
#define IDC_CA_STATUS   1966
#define IDC_CA_NAME     1967
/* VM operations (manager_vmops_win.h, 0.4): the VM list's right-click
 * menu, Clone..., Settings > Storage's Size... */
#define IDD_CLONE       115
#define IDD_DISKSIZE    116
#define IDM_VM_START    1570
#define IDM_VM_SETTINGS 1571
#define IDM_VM_SNAPS    1572
#define IDM_VM_SAVE     1573
#define IDM_VM_CLONE    1574
#define IDM_VM_DELETE   1575
#define IDM_VM_MEMORY   1591   /* Memory...: live_mem_win.h */
#define IDM_VM_CPUS     1590   /* CPUs... of a running VM: live_cpu_win.h (0.7) */
#define IDM_VM_PAUSE    1576   /* Pause / Resume (0.5) */
#define IDM_VM_DISK_ATTACH 1577   /* Attach disk... / Detach disk... (0.6, manager_disk_win.h) */
#define IDM_VM_DISK_DETACH 1578
#define IDC_CL_NAME     1970
#define IDC_CL_PROGRESS 1971
#define IDC_CL_STATUS   1972
#define IDC_CL_LINKED   1976
#define IDC_CL_SNAP     1977
#define IDC_DISK_SIZE   1973
#define IDC_DS_GB       1974
#define IDC_DS_NOW      1975
#define IDC_SECUREBOOT  1980
/* 0.6: groups and tags (manager_labels_win.h), Show command line
 * (manager_cmdline_win.h) */
#define IDC_GEN_GROUP   1985   /* Settings > General */
#define IDC_GEN_TAGS    1986
#define IDC_TAGFILTER   1987   /* the main window: the list's tag filter */
#define IDC_TAGLABEL    1988
#define IDD_CMDLINE     117
#define IDM_VM_CMDLINE  1579
#define IDC_CMD_SHCMD   1990
#define IDC_CMD_SHPS    1991
#define IDC_CMD_EXPAND  1992
#define IDC_CMD_TEXT    1993
#define IDC_CMD_NOTE    1994
#define IDC_CMD_COPY    1995
#define IDC_CMD_INTRO   1996
/* 0.6.1: vslop.exe commands off the UI thread (manager_job_win.h), New VM's
 * note on a drive without sparse files */
#define IDD_JOB         118
#define IDC_JOB_TEXT    1997
#define IDC_JOB_BAR     1998
#define IDC_DISK_SPARSE 1999
/* 0.7.0: Import > Appliance (manager_ova_win.h) */
#define IDD_OVA         119
#define IDC_OVA_SUMMARY 2000
#define IDC_OVA_NAME    2001
#define IDC_OVA_PROGRESS 2002
#define IDC_OVA_STATUS  2003
/* 0.7.0: Settings > Engine (the HCS engine, manager_engine.h, manager_hcs_win.h) */
#define IDC_ENGINE      2010
#define IDC_GPU         2011
#define IDC_GPU_SHIELD  2012
#define IDC_GPU_NOTE    2013
#define IDC_HCS_SB      2014
#define IDC_HCS_SB_WHY  2015
#define IDC_ENGINE_LIMITS 2016
#define IDC_HCS_CERT_CHECK 2017
#define IDC_HCS_CERT_CREATE 2018
#define IDC_MEM_MAX     2030   /* System: mem-max (empty: no line, the memory is fixed while the VM runs) */
#define IDC_TPM_WHY     2019   /* Settings > Security: why the TPM's file is greyed */
/* 0.7.0: a VM's Export... (manager_ovx_win.h) */
#define IDD_OVX         121
#define IDM_VM_EXPORT   1580
#define IDC_OVX_SUMMARY 2004
#define IDC_OVX_PROGRESS 2005
#define IDC_OVX_STATUS  2006
