/* usbfs2 HOST-ONLY image populator config (test/mkimg/mkimg.c): READ-WRITE FatFs, never linked into the NRO or libusbfs2. */
#define FFCONF_DEF	80386	/* Revision ID */

/* HOST ONLY: read-write, to copy test files into an exFAT image made by mkfs.exfat. */
#define FF_FS_READONLY	0
#define FF_FS_MINIMIZE	0
#define FF_USE_FIND		0
#define FF_USE_MKFS		0
#define FF_USE_FASTSEEK	0
#define FF_USE_EXPAND	0
#define FF_USE_CHMOD	0
#define FF_USE_LABEL	0
#define FF_USE_FORWARD	0
#define FF_USE_STRFUNC	0
#define FF_PRINT_LLI	0
#define FF_PRINT_FLOAT	0
#define FF_STRF_ENCODE	0

/* [usbfs2] US code page for short names; long file names on the heap (ff_memalloc), UTF-8 API strings. */
#define FF_CODE_PAGE	437
#define FF_USE_LFN		3
#define FF_MAX_LFN		255
#define FF_LFN_UNICODE	2
#define FF_LFN_BUF		765
#define FF_SFN_BUF		12
#define FF_FS_RPATH		0
#define FF_PATH_DEPTH	10

/* [usbfs2] one FatFs volume per mounted partition (ums0: .. ums7:), volume N = physical drive N in diskio.c, which adds
   the partition's start LBA itself (the partition table is parsed by part.c, not by FatFs). */
#define FF_VOLUMES		8
#define FF_STR_VOLUME_ID	0
#define FF_VOLUME_STRS		"RAM","NAND","CF","SD","SD2","USB","USB2","USB3"
#define FF_MULTI_PARTITION	0

/* [usbfs2] 512-byte and 4 KiB-sector drives (GET_SECTOR_SIZE from READ CAPACITY(10)). */
#define FF_MIN_SS		512
#define FF_MAX_SS		4096
#define FF_LBA64		0
#define FF_MIN_GPT		0x10000000
#define FF_USE_TRIM		0
#define FF_FS_TINY		0

/* [usbfs2] exFAT on. */
#define FF_FS_EXFAT		1

/* [usbfs2] no RTC (read-only: no timestamps are ever written). */
#define FF_FS_NORTC		1
#define FF_NORTC_MON	1
#define FF_NORTC_MDAY	1
#define FF_NORTC_YEAR	2025
#define FF_FS_CRTIME	0
#define FF_FS_NOFSINFO	0
#define FF_FS_LOCK		0

/* [usbfs2] not reentrant: usbfs2.c serialises every FatFs / block / USB call under one mutex. */
#define FF_FS_REENTRANT	0
#define FF_FS_TIMEOUT	1000
