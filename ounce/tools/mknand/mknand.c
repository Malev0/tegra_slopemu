/*
 * mknand: builds an empty NAND user-area image for the Switch 2 research emulator.
 *
 * The image is a GPT disk with the BIS partitions (Switch 1 names and order; Switch 2's own
 * partition table is encrypted in the console dump, so its exact layout is unknown). FAT
 * partitions are formatted with FatFs, the same code the emulator's FS uses to mount them.
 * The file is marked sparse on Windows, so unused space takes no disk space.
 *
 * Usage: mknand <output image>
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <io.h>
#endif
#include "fatfs/ff.h"
#include "fatfs/diskio.h"

#define SECTOR 512ull
#define MiB (1024ull * 1024ull)

typedef struct {
    const char *name;
    uint64_t size;
    int fat_volume; /* FatFs volume index, or -1 for a raw partition. */
    uint32_t cluster_size;
} partition_t;

/* BIS user-area partitions. Volume indices match FF_VOLUME_STRS in fatfs/ffconf.h. */
static const partition_t g_partitions[] = {
    { "PRODINFO",             4 * MiB,    -1, 0 },
    { "PRODINFOF",            8 * MiB,     0, 0 },
    { "BCPKG2-1-Normal-Main", 8 * MiB,    -1, 0 },
    { "BCPKG2-2-Normal-Sub",  8 * MiB,    -1, 0 },
    { "BCPKG2-3-SafeMode-Main", 8 * MiB,  -1, 0 },
    { "BCPKG2-4-SafeMode-Sub",  8 * MiB,  -1, 0 },
    { "BCPKG2-5-Repair-Main", 8 * MiB,    -1, 0 },
    { "BCPKG2-6-Repair-Sub",  8 * MiB,    -1, 0 },
    { "SAFE",                 64 * MiB,    1, 0 },
    { "SYSTEM",               2560 * MiB,  2, 16384 },
    { "USER",                 4096 * MiB,  3, 16384 },
};
#define NUM_PARTITIONS (sizeof(g_partitions) / sizeof(g_partitions[0]))

static FILE *g_image;
static uint64_t g_volume_offset[4];
static uint64_t g_volume_size[4];

/* ---- FatFs disk layer: volume N is the partition at g_volume_offset[N]. ---- */

DSTATUS disk_initialize(BYTE pdrv) { (void)pdrv; return 0; }
DSTATUS disk_status(BYTE pdrv) { (void)pdrv; return 0; }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (_fseeki64(g_image, (long long)(g_volume_offset[pdrv] + sector * SECTOR), SEEK_SET) != 0) return RES_ERROR;
    return fread(buff, SECTOR, count, g_image) == count ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (_fseeki64(g_image, (long long)(g_volume_offset[pdrv] + sector * SECTOR), SEEK_SET) != 0) return RES_ERROR;
    return fwrite(buff, SECTOR, count, g_image) == count ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    switch (cmd) {
        case CTRL_SYNC:        fflush(g_image); return RES_OK;
        case GET_SECTOR_COUNT: *(LBA_t *)buff = (LBA_t)(g_volume_size[pdrv] / SECTOR); return RES_OK;
        case GET_SECTOR_SIZE:  *(WORD *)buff = (WORD)SECTOR; return RES_OK;
        case GET_BLOCK_SIZE:   *(DWORD *)buff = 1; return RES_OK;
        default:               return RES_PARERR;
    }
}

DWORD get_fattime(void) {
    return ((DWORD)(2026 - 1980) << 25) | (1u << 21) | (1u << 16);
}

/* ---- GPT ---- */

static uint32_t crc32(const void *data, size_t size) {
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

static void put_guid(uint8_t *dst, uint32_t a, uint16_t b, uint16_t c, uint64_t d) {
    memcpy(dst + 0, &a, 4);
    memcpy(dst + 4, &b, 2);
    memcpy(dst + 6, &c, 2);
    for (int i = 0; i < 8; ++i) dst[8 + i] = (uint8_t)(d >> (56 - 8 * i));
}

static void write_at(uint64_t offset, const void *data, size_t size) {
    if (_fseeki64(g_image, (long long)offset, SEEK_SET) != 0 || fwrite(data, 1, size, g_image) != size) {
        fprintf(stderr, "write failed at 0x%llx\n", (unsigned long long)offset);
        exit(1);
    }
}

static void write_gpt(uint64_t disk_sectors, const uint64_t *first_lba) {
    enum { NumEntries = 128, EntrySize = 128 };
    static uint8_t entries[NumEntries * EntrySize];
    memset(entries, 0, sizeof(entries));

    for (size_t i = 0; i < NUM_PARTITIONS; ++i) {
        uint8_t *e = entries + i * EntrySize;
        put_guid(e + 0, 0xEBD0A0A2, 0xB9E5, 0x4433, 0x87C068B6B72699C7ull); /* Basic data. */
        put_guid(e + 16, 0x4F55434E, 0x0000, 0x4E41, 0x4E44000000000000ull | i); /* Unique, deterministic. */
        uint64_t first = first_lba[i], last = first + g_partitions[i].size / SECTOR - 1;
        memcpy(e + 32, &first, 8);
        memcpy(e + 40, &last, 8);
        for (size_t c = 0; g_partitions[i].name[c] && c < 36; ++c) {
            e[56 + 2 * c] = (uint8_t)g_partitions[i].name[c];
        }
    }
    const uint32_t entries_crc = crc32(entries, sizeof(entries));
    const uint64_t entry_sectors = sizeof(entries) / SECTOR;
    const uint64_t last_usable = disk_sectors - 1 - entry_sectors - 1;

    for (int backup = 0; backup <= 1; ++backup) {
        uint8_t hdr[SECTOR];
        memset(hdr, 0, sizeof(hdr));
        uint64_t my_lba = backup ? disk_sectors - 1 : 1;
        uint64_t alt_lba = backup ? 1 : disk_sectors - 1;
        uint64_t first_usable = 2 + entry_sectors;
        uint64_t entries_lba = backup ? disk_sectors - 1 - entry_sectors : 2;
        uint32_t u32;
        memcpy(hdr, "EFI PART", 8);
        u32 = 0x00010000; memcpy(hdr + 8, &u32, 4);
        u32 = 92;         memcpy(hdr + 12, &u32, 4);
        memcpy(hdr + 24, &my_lba, 8);
        memcpy(hdr + 32, &alt_lba, 8);
        memcpy(hdr + 40, &first_usable, 8);
        memcpy(hdr + 48, &last_usable, 8);
        put_guid(hdr + 56, 0x4F55434E, 0x4E41, 0x4E44, 0x0000000000000001ull);
        memcpy(hdr + 72, &entries_lba, 8);
        u32 = NumEntries; memcpy(hdr + 80, &u32, 4);
        u32 = EntrySize;  memcpy(hdr + 84, &u32, 4);
        memcpy(hdr + 88, &entries_crc, 4);
        u32 = crc32(hdr, 92); memcpy(hdr + 16, &u32, 4);
        write_at(entries_lba * SECTOR, entries, sizeof(entries));
        write_at(my_lba * SECTOR, hdr, sizeof(hdr));
    }

    /* Protective MBR. */
    uint8_t mbr[SECTOR];
    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 4] = 0xEE;
    uint32_t start = 1, count = disk_sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(disk_sectors - 1);
    memcpy(mbr + 446 + 8, &start, 4);
    memcpy(mbr + 446 + 12, &count, 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    write_at(0, mbr, sizeof(mbr));
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <output image>\n", argv[0]);
        return 1;
    }

    g_image = fopen(argv[1], "w+b");
    if (g_image == NULL) {
        perror(argv[1]);
        return 1;
    }

#ifdef _WIN32
    {
        DWORD returned = 0;
        HANDLE h = (HANDLE)_get_osfhandle(_fileno(g_image));
        if (!DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &returned, NULL)) {
            fprintf(stderr, "warning: could not mark the image sparse; it will use its full size on disk\n");
        }
    }
#endif

    /* Lay out partitions from 1 MiB, each aligned to 1 MiB. */
    uint64_t first_lba[NUM_PARTITIONS];
    uint64_t offset = 1 * MiB;
    for (size_t i = 0; i < NUM_PARTITIONS; ++i) {
        first_lba[i] = offset / SECTOR;
        offset += g_partitions[i].size;
    }
    const uint64_t disk_size = offset + 1 * MiB;
    const uint64_t disk_sectors = disk_size / SECTOR;

    /* Size the file. */
    {
        uint8_t zero = 0;
        write_at(disk_size - 1, &zero, 1);
    }

    write_gpt(disk_sectors, first_lba);

    /* Format the FAT partitions. */
    static BYTE work[64 * 1024];
    for (size_t i = 0; i < NUM_PARTITIONS; ++i) {
        const partition_t *p = &g_partitions[i];
        printf("%-24s LBA %10llu  %6llu MiB  %s\n", p->name, (unsigned long long)first_lba[i], (unsigned long long)(p->size / MiB), p->fat_volume >= 0 ? "FAT" : "raw");
        if (p->fat_volume < 0) continue;

        g_volume_offset[p->fat_volume] = first_lba[i] * SECTOR;
        g_volume_size[p->fat_volume] = p->size;

        char path[16];
        snprintf(path, sizeof(path), "%d:", p->fat_volume);
        const MKFS_PARM opt = { (BYTE)(p->size >= 1024 * MiB ? FM_FAT32 : FM_FAT), 0, 0, 0, p->cluster_size };
        FRESULT fr = f_mkfs(path, &opt, work, sizeof(work));
        if (fr != FR_OK) {
            fprintf(stderr, "f_mkfs(%s) failed: %d\n", p->name, fr);
            return 1;
        }
    }

    fclose(g_image);
    printf("wrote %s (%llu MiB)\n", argv[1], (unsigned long long)(disk_size / MiB));
    return 0;
}
