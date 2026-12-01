/*
 * stock_fat — reserve our part of stock's FAT volume "2:" in stock's own FAT.
 *
 * WHY
 * ---
 * Stock's FatFs volume "2:" (its screenshot store) formally spans W25Q
 * 0x200000-0xFFFFFF: 14 MB, all of it ours except what stock saved. A stock
 * session (the launcher can still run stock) allocates a new file's clusters
 * from the bottom of whatever its FAT calls free, and to that FAT our records
 * are free space. Since 2026-11-30 we also claim 0x600000-0xCFFFFF (fpgacores,
 * busdata, gallery2; the owner's split), which stock would reach long before
 * the old 0xD00000+ regions.
 *
 * So the claim is written where stock looks: every FAT entry of the clusters
 * from 0x600000 to the end of the volume (0xFFFFFF, which also covers fwcache
 * and the whole top 1 MB) is set to FAT12's "bad cluster" value 0xFF7, in both
 * FAT copies. FatFs, Windows, macOS and fsck all skip bad clusters and none of
 * them frees one, so no file, directory or host over stock's USB Sharing can
 * be given that space. No directory entry is needed, so the root directory is
 * left exactly as it is (on bench unit #2 it is erased flash, 0xFF, read
 * 2026-11-30, though the 2026-04-08 dump listed three directories there; as
 * FatFs takes only 0x00 and 0xE5 entries as free, stock can probably create
 * no file there at all, inferred, not tried). What a mark cannot survive is a reformat of "2:": stock would then
 * allocate from 0x209000 upward again, which is why the region table puts the
 * data that is hardest to make again highest. Our data itself survives a
 * reformat (it rewrites only the boot sector, the FATs and the root), and the
 * claim's log below lets the install take the span back with it.
 *
 * OWNERSHIP IS PER UNIT
 * ---------------------
 * The firmware is public; another unit's "2:" may hold someone's screenshots
 * in that span. The CLAIMED regions (flash_regions.h) therefore stay refused
 * until stock_fat_confirm() has read THIS unit's FAT and found the marks (and
 * the claim's record, see THE CLAIM'S LOG), and
 * the marks are only ever written by stock_fat_install(), an explicit command,
 * which refuses unless the boot sector is the geometry below, the two FAT
 * copies agree, every entry of the span is free (0) or already marked, and the
 * newly claimed regions hold nothing (unless the log says they were ours, see
 * THE CLAIM'S LOG): every cluster erased (0xFF), or the
 * cluster of an empty directory ("." pointing at itself, "..", zeros) that the
 * FAT calls free: no file's data. Unit #2 has three (0x210000, 0x220000 and,
 * in the claimed span, 0xCB2000 = cluster 2731), dated 2020-01-01 (an unset
 * clock); whether they are the April dump's three directories, orphaned when
 * that FAT and root were rewritten, or failed f_mkdir calls is not known.
 *
 * THE CLAIM'S LOG
 * ---------------
 * Once our data sits in the claimed regions they are no longer blank, so after
 * a reformat the blank rule alone would refuse them for ever. The claim's log
 * (SFAT_LOG_REGION, one sector at the top of the span, the last place stock
 * would reach) says which unit's span was ours: fixed-size records, appended,
 * each naming this firmware's span (clusters and bytes) and format version. A
 * record is written OPEN before the first FAT erase (the install's journal,
 * see POWER CUTS) and closed by programming its state word to DONE once both
 * FAT copies are verified marked; neither step erases. So:
 *   - the CLAIMED regions unlock only when the marks are there AND the newest
 *     record is DONE, and they are only ever written while unlocked: any data
 *     of ours in them has a DONE record behind it;
 *   - the install takes a span whose FAT is free as before if the regions are
 *     blank, and also, without reading them, if some record is DONE: the span
 *     was ours, a reformat dropped the marks but not our data. Without a DONE
 *     record anything else in them is still refused (NOT_BLANK), and a stock
 *     file in the span is refused either way (IN_USE);
 *   - marks without a DONE record (marks written by a firmware before the log,
 *     or an install cut between its last FAT write and DONE) read UNRECORDED:
 *     the marks alone prove the span ours, so the install only writes the
 *     record (no blank check, no FAT erase);
 *   - the log is erased only when it is full and either the marks are verified
 *     (the install then writes this claim's record again at once; a cut in
 *     between reads UNRECORDED) or no record in it is DONE. The install starts
 *     the log again whenever it ends a claim with no slot left, so the next
 *     reformat always finds room.
 * A DONE record proves the span was ours, not that every byte in it still is:
 * after a reformat, stock may have written and deleted files there. Region
 * users validate their own data (headers, CRCs) as they always must.
 *
 * POWER CUTS
 * ----------
 * FAT entries are programmed bits, so marking needs an erase of each FAT
 * sector (2 per copy). FAT1 is rewritten from FAT2, then FAT2 from FAT1, a page
 * at a time, so there is always one intact copy to rebuild from. An erased or
 * half-programmed FAT sector reads 0xFF, i.e. entries 0xFFF ("end of chain",
 * in use): an interrupted install leaves stock unable to allocate there, never
 * able to allocate over us. stock_fat_install() recognises every interrupted
 * state and finishes it (tests/test_stock_fat.c cuts the power at every step).
 * It does so only while its journal (the newest record of the log, still OPEN)
 * says the install was ours: FAT copies that differ without it, e.g. stock cut
 * between its own two FAT writes, are refused, so a file FAT1 alone records is
 * never taken; a DONE record is never taken for a journal. A record cut while
 * being written has every 1 bit of the record (NOR), so the next install
 * writes the same record into the same slot.
 *
 * Plain C over flash_regions.h: host-tested against the NOR model.
 */
#ifndef STOCK_FAT_H
#define STOCK_FAT_H

#include <stdbool.h>
#include <stdint.h>

#include "flash_regions.h"

/* Stock's FAT "2:" as its BPB describes it (identical in the 2026-04-08 and
 * 2026-06-13 archived dumps, analysis_v120/w25q128_flash_map_2026-06-13.md,
 * and on unit #2 read 2026-11-30). The install refuses any other geometry. */
#define SFAT_REGION             FLASH_REGION_USERFAT
#define SFAT_BYTES_PER_SECTOR   4096u    /* = the W25Q erase sector           */
#define SFAT_SECTORS_PER_CLUSTER 1u
#define SFAT_RESERVED_SECTORS   1u
#define SFAT_NUM_FATS           2u
#define SFAT_ROOT_ENTRIES       512u
#define SFAT_TOTAL_SECTORS      3584u    /* 14 MB: 0x200000-0xFFFFFF          */
#define SFAT_MEDIA              0xF8u
#define SFAT_SECTORS_PER_FAT    2u
#define SFAT_DIRENT_SIZE        32u
#define SFAT_DIRENT_ATTR        11u      /* attribute byte of a directory entry */
#define SFAT_DIRENT_CLUSTER     26u      /* its first cluster, u16              */
#define SFAT_ATTR_DIR           0x10u
#define SFAT_BOOT_SIG_OFFSET    510u     /* 0x55 0xAA                          */

#define SFAT_FAT_BYTES          (SFAT_SECTORS_PER_FAT * SFAT_BYTES_PER_SECTOR)
#define SFAT_FAT_OFFSET(k)      ((SFAT_RESERVED_SECTORS + (k) * SFAT_SECTORS_PER_FAT) * SFAT_BYTES_PER_SECTOR)
#define SFAT_ROOT_OFFSET        SFAT_FAT_OFFSET(SFAT_NUM_FATS)
#define SFAT_DATA_OFFSET        (SFAT_ROOT_OFFSET + SFAT_ROOT_ENTRIES * SFAT_DIRENT_SIZE)
#define SFAT_CLUSTER_SIZE       (SFAT_BYTES_PER_SECTOR * SFAT_SECTORS_PER_CLUSTER)
#define SFAT_CLUSTERS           ((SFAT_TOTAL_SECTORS - SFAT_DATA_OFFSET / SFAT_BYTES_PER_SECTOR) \
                                 / SFAT_SECTORS_PER_CLUSTER)
#define SFAT_FIRST_CLUSTER      2u       /* FAT numbering: 0 and 1 are reserved */
#define SFAT_BAD                0xFF7u   /* FAT12 "bad cluster"                 */
#define SFAT_ENTRY_MASK         0xFFFu

/* The claimed span starts at the first CLAIMED region and runs to the end of
 * the volume. */
#define SFAT_CLAIM_FIRST_REGION FLASH_REGION_FPGACORES

/* The claim's log (see THE CLAIM'S LOG). A record is 8 words: magic, first
 * cluster, last cluster, ~magic (version 1, the journal before the log, was
 * those four alone and erased after each install), version, first and end
 * byte of the CLAIMED regions, state. A record is valid when its first seven
 * words are exactly what this firmware writes, so a record of another span or
 * format is not ours (no CRC: the content is fixed, compared whole). */
#define SFAT_LOG_REGION         FLASH_REGION_CLAIMLOG
#define SFAT_RECORD_MAGIC       0x4C434653u   /* "SFCL" little-endian */
#define SFAT_RECORD_VERSION     2u
#define SFAT_RECORD_WORDS       8u
#define SFAT_RECORD_STATE       7u            /* index of the state word */
#define SFAT_RECORD_BYTES       (SFAT_RECORD_WORDS * 4u)
#define SFAT_RECORD_OPEN        0xFFFFFFFFu   /* erased: the install runs     */
#define SFAT_RECORD_DONE        0x00000000u   /* every bit programmed, so no
                                               * cut write of it reads DONE  */
#define SFAT_LOG_SLOTS          (FLASH_REGION_SECTOR_SIZE / SFAT_RECORD_BYTES)   /* 128 */

typedef enum {
    STOCK_FAT_CLAIMED = 0,     /* both copies marked: the span is ours          */
    STOCK_FAT_FREE,            /* not marked, nothing of stock's in the span:
                                * stock_fat_install() may claim it              */
    STOCK_FAT_INTERRUPTED,     /* an install was cut short; install finishes it */
    STOCK_FAT_UNRECORDED,      /* both copies marked, but the log's newest record
                                * is not DONE (or there is none): regions stay
                                * locked; install writes the record             */
    STOCK_FAT_IN_USE,          /* a stock file holds a cluster of the span      */
    STOCK_FAT_NOT_BLANK,       /* free in the FAT, no DONE record, and the
                                * claimed regions hold data (a deleted file's
                                * remains); install only                        */
    STOCK_FAT_FOREIGN,         /* boot sector not the geometry above            */
    STOCK_FAT_INCONSISTENT,    /* the two FAT copies disagree in a way no
                                * install of ours leaves                        */
    STOCK_FAT_IO,              /* region layer refused or failed                */
} stock_fat_state_t;

const char *stock_fat_strstate(stock_fat_state_t s);

/* First and last cluster of the claimed span, and its first byte. */
uint32_t stock_fat_claim_first_cluster(void);
uint32_t stock_fat_claim_last_cluster(void);
uint32_t stock_fat_claim_start(void);

/* Read-only, quick (the boot sector, the two FATs and the log): what they say.
 * *detail (may be NULL) gets the first cluster in use (IN_USE). FREE does not
 * yet say the regions are blank: install reads them (7 MB, ~20 s on the unit). */
stock_fat_state_t stock_fat_check(uint32_t *detail);

/* Boot-time, quick (reads the two FATs and the log): CLAIMED -> flash_regions_set_claimed(true). */
bool stock_fat_confirm(void);

/* Write the marks (or finish an interrupted install, or only the record when
 * the marks are there), verify, close the record, confirm. Returns
 * STOCK_FAT_CLAIMED on success, *detail = the empty directory clusters found in
 * the claimed regions (left as they are; ours to erase; 0 when a DONE record
 * spared the blank check or the span was marked already), or NOT_BLANK with
 * *detail = the first address holding anything else. A refusal from the checks
 * (it writes from FREE, INTERRUPTED and UNRECORDED only) writes nothing;
 * STOCK_FAT_IO in the middle leaves a state that the next call finishes. */
stock_fat_state_t stock_fat_install(uint32_t *detail);

#endif /* STOCK_FAT_H */
