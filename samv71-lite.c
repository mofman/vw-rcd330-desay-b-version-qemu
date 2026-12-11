/*
 * samv71-lite: a minimal Microchip ATSAMV71 machine for QEMU, made to boot the RCD 330's own MCU firmware
 * (radio.bin, the Cortex-M7 behind the DRA7's McSPI2). Companion of dra7-lite, built the same way.
 *
 * Modelled for real: the Cortex-M7 with its NVIC, SysTick and MPU (QEMU's armv7m), 1 MB of flash at
 * 0x00400000 (also seen at 0x00000000, boot from flash), 384 KB of SRAM at 0x20400000, and the flash
 * controller (EEFC at 0x400e0c00): page latch, write page, erase page/sector/all, GETD and GPNVM bits.
 *
 * Everything else in the peripheral space (0x40000000-0x5fffffff) is a "register file", as in dra7-lite:
 * reads return the last value written, values the firmware waits for are forced from a text file
 * (SAMV71_REGS), every address touched is logged once with the code address (SAMV71_LOG), and a register
 * read over and over (a polling loop) is reported.
 *
 * Also modelled: the Timer Counters TC0-TC3 (see sam_tc_read), the AES engine (sam_aes_run), the PIO ports,
 * XDMAC, SPI0/SPI1 as slaves and the link to the SoC side (see sam_link_read), the reset controller (RSTC_CR resets the chip; RSTC_SR.RSTTYP says why; the backup registers
 * GPBR survive) and the watchdog (WDT, 16 s from reset unless disabled). Each reset is logged with its code
 * address; SAMV71_MAX_RESETS=N stops QEMU at the N-th reset, so a reset loop ends the run.
 *
 * Rule file, one rule per line:   ADDRESS [MASK] VALUE   # comment
 * On a read, the bits in MASK (default all) come from VALUE, the rest from the last write.
 *                                 ADDRESS tx             # comment
 * a transmit register: each byte written is appended to SAMV71_UART (default: the log), with its address.
 *
 * The firmware is given with -kernel radio.bin (raw image, loaded at 0x00400000; the rest of flash is 0xff).
 *
 * This file is part of vw-rcd330-desay-b-version-qemu. GPL-2.0-or-later, like QEMU.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/boot.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/machines-qom.h"
#include "system/system.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "qemu/timer.h"
#include "crypto/aes.h"
#include "chardev/char-fe.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"

#define SAMV71_FLASH_BASE  0x00400000ULL
#define SAMV71_FLASH_SIZE  (1 * MiB)
#define SAMV71_PAGE        512
#define SAMV71_SRAM_BASE   0x20400000ULL
#define SAMV71_SRAM_SIZE   (384 * KiB)
#define SAMV71_REGS_BASE   0x40000000ULL
#define SAMV71_REGS_SIZE   0x20000000ULL
#define SAMV71_EEFC        0x400e0c00ULL
#define SAMV71_NUM_IRQ     80
#define SAMV71_CPU_HZ      300000000
#define SAMV71_POLL_REPORT 2000
#define SAMV71_RSTC_CR     0x400e1800ULL
#define SAMV71_RSTC_SR     0x400e1804ULL
#define SAMV71_WDT_CR      0x400e1850ULL
#define SAMV71_WDT_MR      0x400e1854ULL
#define SAMV71_GPBR        0x400e1890ULL
#define SAMV71_TRNG_ODATA  0x40070050ULL
#define SAMV71_MCAN0       0x40030000ULL
#define SAMV71_MCAN1       0x40034000ULL

static FILE *sam_log, *sam_uart;

/* ---- Register file ---- */

typedef struct {
    uint32_t val, mask, force;
    uint32_t touched;   /* 1 = read logged, 2 = write logged */
    bool tx;
} SamReg;

static GHashTable *sam_regs;
static hwaddr sam_last_read = -1;
static uint64_t sam_repeat;

static SamReg *sam_reg(hwaddr word)
{
    SamReg *r = g_hash_table_lookup(sam_regs, (gpointer)(uintptr_t)word);
    if (!r) {
        r = g_new0(SamReg, 1);
        g_hash_table_insert(sam_regs, (gpointer)(uintptr_t)word, r);
    }
    return r;
}

static void sam_where(uint32_t *pc, uint32_t *lr)
{
    *pc = *lr = 0;
    if (current_cpu) {
        CPUARMState *env = cpu_env(current_cpu);
        *pc = env->regs[15];    /* start of the translated block: approximate */
        *lr = env->regs[14];
    }
}

/* ---- Reset controller and watchdog ---- */

static uint32_t sam_rsttyp;     /* RSTC_SR.RSTTYP: 0 power-on, 2 watchdog, 3 software */
static int sam_resets, sam_max_resets;
static QEMUTimer *sam_wdt_timer;

static void sam_request_reset(uint32_t type, const char *why)
{
    uint32_t pc, lr;

    sam_where(&pc, &lr);
    sam_resets++;
    sam_rsttyp = type;
    fprintf(sam_log, "RESET %d: %s  pc~%08x lr=%08x  GPBR0-3 %08x %08x %08x %08x\n", sam_resets, why, pc, lr,
            sam_reg(SAMV71_GPBR)->val, sam_reg(SAMV71_GPBR + 4)->val, sam_reg(SAMV71_GPBR + 8)->val,
            sam_reg(SAMV71_GPBR + 12)->val);
    if (sam_max_resets && sam_resets >= sam_max_resets) {
        fprintf(sam_log, "STOP: %d resets (SAMV71_MAX_RESETS)\n", sam_resets);
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    } else {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

/*
 * Watchdog (WDT): enabled at reset with WDV 0xfff (16 s at SLCK/128), resets the chip when it runs out
 * unless WDT_MR.WDDIS is set. WDT_CR with key 0xa5 and WDRSTT restarts it. Counted in virtual time.
 */
static void sam_wdt_kick(void)
{
    uint32_t mr = sam_reg(SAMV71_WDT_MR)->touched & 2 ? sam_reg(SAMV71_WDT_MR)->val : 0x3fff2fff;
    uint32_t wdv = mr & 0xfff;

    if (mr & (1u << 15)) {
        timer_del(sam_wdt_timer);
        return;
    }
    timer_mod(sam_wdt_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)(wdv + 1) * 128 * NANOSECONDS_PER_SECOND / 32768);
}

static void sam_wdt_expired(void *opaque)
{
    uint32_t mr = sam_reg(SAMV71_WDT_MR)->touched & 2 ? sam_reg(SAMV71_WDT_MR)->val : 0x3fff2fff;

    fprintf(sam_log, "WATCHDOG ran out (WDT_MR %08x)\n", mr);
    if (mr & (1u << 13)) {  /* WDRSTEN */
        sam_request_reset(2, "watchdog");
    }
}

static void sam_reset_regs(gpointer key, gpointer value, gpointer opaque)
{
    hwaddr a = (hwaddr)(uintptr_t)key;
    SamReg *r = value;

    if (a < SAMV71_GPBR || a >= SAMV71_GPBR + 0x20) {   /* the backup registers survive a reset */
        r->val = 0;
    }
    r->touched = 0;     /* log every boot's accesses again */
}

static void sam_machine_reset(void *opaque)
{
    fprintf(sam_log, "--- boot %d (RSTTYP %u) ---\n", sam_resets, sam_rsttyp);
    g_hash_table_foreach(sam_regs, sam_reset_regs, NULL);
    sam_last_read = -1;
    sam_wdt_kick();
}

static uint64_t sam_regs_read(void *opaque, hwaddr off, unsigned size)
{
    hwaddr addr = SAMV71_REGS_BASE + off, word = addr & ~3ULL;
    SamReg *r = sam_reg(word);
    uint32_t v = (r->val & ~r->mask) | (r->force & r->mask), pc, lr;

    if (word == SAMV71_RSTC_SR) {
        v = deposit32(v, 8, 3, sam_rsttyp);     /* RSTTYP: why the last reset happened */
    } else if (word == SAMV71_TRNG_ODATA) {
        /* TRNG output: a fixed-seed xorshift, so runs repeat (DATRDY is a rule in the rule file) */
        static uint32_t x = 0x2545f491;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        v = x;
    }
    if (!(r->touched & 1)) {
        r->touched |= 1;
        sam_where(&pc, &lr);
        fprintf(sam_log, "R %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, v, pc, lr);
    }
    if (word == sam_last_read) {
        if (++sam_repeat == SAMV71_POLL_REPORT) {
            sam_where(&pc, &lr);
            fprintf(sam_log, "POLL %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, v, pc, lr);
        }
    } else {
        sam_last_read = word;
        sam_repeat = 0;
    }
    return extract32(v, (addr & 3) * 8, size * 8);
}

static void sam_regs_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    hwaddr addr = SAMV71_REGS_BASE + off, word = addr & ~3ULL;
    SamReg *r = sam_reg(word);
    uint32_t pc, lr;

    r->val = deposit32(r->val, (addr & 3) * 8, size * 8, data);
    if (r->tx) {
        static hwaddr last_tx = -1;
        if (word != last_tx) {
            fprintf(sam_uart, "\n[tx %08" PRIx64 "] ", word);
            last_tx = word;
        }
        fputc((int)(data & 0xff), sam_uart);
        fflush(sam_uart);
    }
    if (!(r->touched & 2)) {
        r->touched |= 2;
        sam_where(&pc, &lr);
        fprintf(sam_log, "W %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, r->val, pc, lr);
    }
    sam_last_read = -1;

    if (word == SAMV71_RSTC_CR && (r->val >> 24) == 0xa5 && (r->val & 1)) {
        sam_request_reset(3, "RSTC_CR PROCRST (software reset)");
    } else if (word == SAMV71_WDT_CR && (r->val >> 24) == 0xa5 && (r->val & 1)) {
        sam_wdt_kick();
    } else if (word == SAMV71_WDT_MR) {
        sam_wdt_kick();
    }
}

static const MemoryRegionOps sam_regs_ops = {
    .read = sam_regs_read,
    .write = sam_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },   /* LDRD/STRD are one 8-byte access */
};

static void sam_load_rules(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;

    if (!f) {
        error_report("samv71-lite: cannot open SAMV71_REGS file %s", path);
        exit(1);
    }
    while (fgets(line, sizeof(line), f)) {
        unsigned long long a, b, c;
        char *hash = strchr(line, '#');
        if (hash) {
            *hash = 0;
        }
        if (sscanf(line, "%llx", &a) == 1 && strstr(line, "tx")) {
            sam_reg(a & ~3ULL)->tx = true;
            n++;
            continue;
        }
        int k = sscanf(line, "%llx %llx %llx", &a, &b, &c);
        if (k < 2) {
            continue;
        }
        SamReg *r = sam_reg(a & ~3ULL);
        r->mask = k == 2 ? 0xffffffff : b;
        r->force = k == 2 ? b : c;
        n++;
    }
    fclose(f);
    fprintf(sam_log, "# %d register rules from %s\n", n, path);
}

/* ---- Flash and its controller (EEFC) ---- */

static MemoryRegion sam_flash;
static uint8_t *sam_flash_mem;
static uint32_t sam_latch[SAMV71_PAGE / 4];
static uint32_t sam_eefc_fmr, sam_eefc_fsr = 1, sam_gpnvm = 0x2; /* GPNVM1: boot from flash */
static uint32_t sam_frr[8];
static int sam_frr_n, sam_frr_i;

/*
 * Unique identifier and user signature: after STUI or STUS, reads at the start of flash return them (FRDY low)
 * until SPUI or SPUS. The region leaves ROMD mode meanwhile, so reads come here. The user signature starts
 * erased (0xff); the unique ID is made up.
 */
static int sam_flash_mode;      /* 0 array, 1 unique ID, 2 user signature */
static uint8_t sam_usig[SAMV71_PAGE];
static const uint8_t sam_uid[16] = "samv71-lite-uid";

static uint64_t sam_flash_read(void *opaque, hwaddr off, unsigned size)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        hwaddr o = off + i;
        /* Only the first bytes of flash show the ID or signature; the rest stays the array, so an interrupt
         * taken inside the firmware's RAM routine still fetches its vector and handler. */
        uint8_t b = sam_flash_mode == 1 && o < sizeof(sam_uid) ? sam_uid[o] :
                    sam_flash_mode == 2 && o < SAMV71_PAGE ? sam_usig[o] : sam_flash_mem[o];
        v |= (uint64_t)b << (8 * i);
    }
    return v;
}

static void sam_flash_set_mode(int mode)
{
    sam_flash_mode = mode;
    memory_region_rom_device_set_romd(&sam_flash, mode == 0);
}

static void sam_flash_reset(void *opaque)
{
    sam_flash_set_mode(0);
    sam_eefc_fsr = 1;
    sam_frr_n = 0;
    memset(sam_latch, 0xff, sizeof(sam_latch));
}

static void sam_flash_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    /* A write to flash fills the page latch (by word in the page), as on the chip. */
    uint32_t *w = &sam_latch[(off % SAMV71_PAGE) / 4];
    *w = deposit32(*w, (off & 3) * 8, size * 8, data);
}

static const MemoryRegionOps sam_flash_ops = {
    .read = sam_flash_read,
    .write = sam_flash_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },   /* LDRD/STRD are one 8-byte access */
};

static void sam_flash_erase(uint32_t off, uint32_t len)
{
    if (off < SAMV71_FLASH_SIZE) {
        len = MIN(len, SAMV71_FLASH_SIZE - off);
        memset(sam_flash_mem + off, 0xff, len);
        memory_region_flush_rom_device(&sam_flash, off, len);
    }
}

static void sam_eefc_command(uint32_t fcr)
{
    uint32_t cmd = fcr & 0xff, arg = (fcr >> 8) & 0xffff, pc, lr;
    uint32_t page_off = arg * SAMV71_PAGE;

    sam_where(&pc, &lr);
    fprintf(sam_log, "EEFC cmd %02x arg %04x (flash +%06x)  pc~%08x lr=%08x\n", cmd, arg, page_off, pc, lr);
    if ((fcr >> 24) != 0x5a) {
        sam_eefc_fsr = 1 | 2;   /* FRDY, FCMDE */
        return;
    }
    sam_eefc_fsr = 1;
    switch (cmd) {
    case 0x00:  /* GETD: flash descriptor through FRR */
        sam_frr[0] = 0xa1220a00;  /* FL_ID (not checked against a real part) */
        sam_frr[1] = SAMV71_FLASH_SIZE;
        sam_frr[2] = SAMV71_PAGE;
        sam_frr[3] = 1;           /* planes */
        sam_frr[4] = SAMV71_FLASH_SIZE;
        sam_frr[5] = SAMV71_FLASH_SIZE / (16 * KiB);  /* lock regions */
        sam_frr[6] = 16 * KiB;
        sam_frr_n = 7;
        sam_frr_i = 0;
        break;
    case 0x03: case 0x04:  /* EWP, EWPL: erase the page, then write it */
        sam_flash_erase(page_off, SAMV71_PAGE);
        /* fall through */
    case 0x01: case 0x02:  /* WP, WPL: program the page from the latch (can only clear bits) */
        if (page_off + SAMV71_PAGE <= SAMV71_FLASH_SIZE) {
            for (int i = 0; i < SAMV71_PAGE / 4; i++) {
                uint32_t old = ldl_le_p(sam_flash_mem + page_off + i * 4);
                stl_le_p(sam_flash_mem + page_off + i * 4, old & sam_latch[i]);
            }
            memory_region_flush_rom_device(&sam_flash, page_off, SAMV71_PAGE);
        }
        memset(sam_latch, 0xff, sizeof(sam_latch));
        break;
    case 0x05:  /* EA */
        sam_flash_erase(0, SAMV71_FLASH_SIZE);
        break;
    case 0x07: {  /* EPA: FARG[1:0] 4/8/16/32 pages, page number in FARG[15:2] */
        uint32_t n = 4u << (arg & 3);
        sam_flash_erase((arg & ~3u) * SAMV71_PAGE & ~(n * SAMV71_PAGE - 1), n * SAMV71_PAGE);
        break;
    }
    case 0x11: {  /* ES: sector 0 is 8 KB + 8 KB + 112 KB, then 128 KB sectors */
        uint32_t start, len;
        if (page_off < 16 * KiB) {
            start = page_off & ~(8 * KiB - 1); len = 8 * KiB;
        } else if (page_off < 128 * KiB) {
            start = 16 * KiB; len = 112 * KiB;
        } else {
            start = page_off & ~(128 * KiB - 1); len = 128 * KiB;
        }
        sam_flash_erase(start, len);
        break;
    }
    case 0x0e: sam_flash_set_mode(1); sam_eefc_fsr = 0; break;  /* STUI: FRDY low until SPUI */
    case 0x0f: sam_flash_set_mode(0); break;                    /* SPUI */
    case 0x14: sam_flash_set_mode(2); sam_eefc_fsr = 0; break;  /* STUS: FRDY low until SPUS */
    case 0x15: sam_flash_set_mode(0); break;                    /* SPUS */
    case 0x12:  /* WUS: write the user signature from the latch */
        for (int i = 0; i < SAMV71_PAGE / 4; i++) {
            stl_le_p(sam_usig + i * 4, ldl_le_p(sam_usig + i * 4) & sam_latch[i]);
        }
        memset(sam_latch, 0xff, sizeof(sam_latch));
        break;
    case 0x13: memset(sam_usig, 0xff, sizeof(sam_usig)); break; /* EUS */
    case 0x0b: sam_gpnvm |= 1u << arg; break;   /* SGPB */
    case 0x0c: sam_gpnvm &= ~(1u << arg); break; /* CGPB */
    case 0x0d:  /* GGPB */
        sam_frr[0] = sam_gpnvm;
        sam_frr_n = 1;
        sam_frr_i = 0;
        break;
    case 0x08: case 0x09: case 0x0a:  /* lock bits: nothing is ever locked */
        sam_frr[0] = 0;
        sam_frr_n = 1;
        sam_frr_i = 0;
        break;
    default:
        fprintf(sam_log, "EEFC: command %02x not modelled\n", cmd);
        break;
    }
}

static uint64_t sam_eefc_read(void *opaque, hwaddr off, unsigned size)
{
    switch (off) {
    case 0x0: return sam_eefc_fmr;
    case 0x8: {
        uint32_t v = sam_eefc_fsr;
        sam_eefc_fsr &= 1;      /* error bits clear on read */
        return v;
    }
    case 0xc: return sam_frr_i < sam_frr_n ? sam_frr[sam_frr_i++] : 0;
    default:  return 0;
    }
}

static void sam_eefc_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    if (off == 0x0) {
        sam_eefc_fmr = data;
    } else if (off == 0x4) {
        sam_eefc_command(data);
    }
}

static const MemoryRegionOps sam_eefc_ops = {
    .read = sam_eefc_read,
    .write = sam_eefc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- Timer Counters (TC0-TC3, 3 channels each) ---- */

/*
 * A 16-bit counter per channel, run from QEMU's virtual clock while enabled (CCR CLKEN + SWTRG). It wraps at
 * RC in waveform mode UP_RC (or capture mode with CPCTRG), else at 0xffff. RC compare (CPCS) and overflow
 * (COVFS) set SR flags, cleared by reading SR, and raise the channel's interrupt when enabled in IMR.
 * Clocks: MCK/8, /32, /128 (MCK = SAMV71_MCK_HZ, default 100 MHz) and SLCK 32768 Hz; PCK6 and the external
 * clocks are taken as 1 MHz and stopped. Registers not modelled here keep the last value written.
 */
typedef struct {
    uint32_t cmr, ra, rb, rc, sr, imr, emr, smmr;
    bool running;
    int64_t start_ns;
    qemu_irq irq;
    QEMUTimer *timer;
} SamTcCh;

static SamTcCh sam_tc[4][3];
static const hwaddr sam_tc_base[4] = { 0x4000c000, 0x40010000, 0x40014000, 0x40054000 };
static const int sam_tc_pid[4] = { 23, 26, 47, 50 };
static uint64_t sam_mck_hz = 100000000;

static uint64_t sam_tc_hz(SamTcCh *c)
{
    switch (c->cmr & 7) {
    case 1: return sam_mck_hz / 8;
    case 2: return sam_mck_hz / 32;
    case 3: return sam_mck_hz / 128;
    case 4: return 32768;
    case 0: return 1000000;
    default: return 0;
    }
}

static uint32_t sam_tc_top(SamTcCh *c)
{
    bool wave = c->cmr & (1u << 15);
    bool up_rc = wave ? ((c->cmr >> 13) & 3) == 2 : (c->cmr & (1u << 14));
    return up_rc && c->rc ? c->rc : 0x10000;
}

static uint64_t sam_tc_ticks(SamTcCh *c)
{
    uint64_t hz = sam_tc_hz(c);
    if (!c->running || !hz) {
        return 0;
    }
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->start_ns, hz, NANOSECONDS_PER_SECOND);
}

static void sam_tc_update_irq(SamTcCh *c)
{
    qemu_set_irq(c->irq, (c->sr & c->imr & 0xff) != 0);
}

/* Schedule the timer for the next wrap (RC compare or overflow) when its interrupt is enabled. */
static void sam_tc_schedule(SamTcCh *c)
{
    uint64_t hz = sam_tc_hz(c), top = sam_tc_top(c), ticks, next;

    if (!c->running || !hz || !(c->imr & 0x11)) {
        timer_del(c->timer);
        return;
    }
    ticks = sam_tc_ticks(c);
    next = (ticks / top + 1) * top;
    timer_mod(c->timer, c->start_ns + muldiv64(next, NANOSECONDS_PER_SECOND, hz));
}

static void sam_tc_expired(void *opaque)
{
    SamTcCh *c = opaque;

    c->sr |= sam_tc_top(c) == 0x10000 ? 0x01 : 0x10;   /* COVFS or CPCS */
    sam_tc_update_irq(c);
    sam_tc_schedule(c);
}

static uint64_t sam_tc_read(void *opaque, hwaddr off, unsigned size)
{
    int t = (uintptr_t)opaque, ch = off / 0x40;
    SamTcCh *c;
    uint32_t v;

    if (ch > 2) {
        return sam_regs_read(NULL, sam_tc_base[t] + off - SAMV71_REGS_BASE, size);
    }
    c = &sam_tc[t][ch];
    switch (off & 0x3f) {
    case 0x04: return c->cmr;
    case 0x08: return c->smmr;
    case 0x10: return sam_tc_ticks(c) % sam_tc_top(c);
    case 0x14: return c->ra;
    case 0x18: return c->rb;
    case 0x1c: return c->rc;
    case 0x20:
        v = c->sr | (c->running ? 1u << 16 : 0);
        c->sr = 0;
        sam_tc_update_irq(c);
        return v;
    case 0x2c: return c->imr;
    case 0x30: return c->emr;
    default:   return 0;
    }
}

static void sam_tc_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    int t = (uintptr_t)opaque, ch = off / 0x40;
    SamTcCh *c;
    uint32_t pc, lr;

    if (ch > 2) {
        if (off == 0xc0 && (data & 1)) {    /* BCR SYNC: software trigger on all three channels */
            for (int i = 0; i < 3; i++) {
                sam_tc[t][i].start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                sam_tc_schedule(&sam_tc[t][i]);
            }
        }
        sam_regs_write(NULL, sam_tc_base[t] + off - SAMV71_REGS_BASE, data, size);
        return;
    }
    c = &sam_tc[t][ch];
    switch (off & 0x3f) {
    case 0x00:  /* CCR */
        if (data & 2) {
            c->running = false;
        } else if (data & 1) {
            if (!c->running || (data & 4)) {
                c->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            c->running = true;
        } else if ((data & 4) && c->running) {
            c->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        sam_where(&pc, &lr);
        fprintf(sam_log, "TC%d.%d CCR %x: %s, %" PRIu64 " Hz, top %u, IMR %x  pc~%08x lr=%08x\n", t, ch,
                (unsigned)data, c->running ? "running" : "stopped", sam_tc_hz(c), sam_tc_top(c), c->imr, pc, lr);
        break;
    case 0x04: c->cmr = data; break;
    case 0x08: c->smmr = data; break;
    case 0x14: c->ra = data & 0xffff; break;
    case 0x18: c->rb = data & 0xffff; break;
    case 0x1c: c->rc = data & 0xffff; break;
    case 0x24: c->imr |= data; break;
    case 0x28: c->imr &= ~data; break;
    case 0x30: c->emr = data; break;
    }
    sam_tc_update_irq(c);
    sam_tc_schedule(c);
}

static const MemoryRegionOps sam_tc_ops = {
    .read = sam_tc_read,
    .write = sam_tc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_tc_reset(void *opaque)
{
    for (int t = 0; t < 4; t++) {
        for (int ch = 0; ch < 3; ch++) {
            SamTcCh *c = &sam_tc[t][ch];
            timer_del(c->timer);
            c->cmr = c->ra = c->rb = c->rc = c->sr = c->imr = c->emr = c->smmr = 0;
            c->running = false;
            qemu_set_irq(c->irq, 0);
        }
    }
}

static void sam_tc_init(MemoryRegion *sysmem, DeviceState *armv7m)
{
    const char *mck = getenv("SAMV71_MCK_HZ");

    if (mck) {
        sam_mck_hz = strtoull(mck, NULL, 0);
    }
    for (int t = 0; t < 4; t++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);
        memory_region_init_io(mr, NULL, &sam_tc_ops, (void *)(uintptr_t)t, "samv71.tc", 0x100);
        memory_region_add_subregion(sysmem, sam_tc_base[t], mr);
        for (int ch = 0; ch < 3; ch++) {
            sam_tc[t][ch].irq = qdev_get_gpio_in(armv7m, sam_tc_pid[t] + ch);
            sam_tc[t][ch].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sam_tc_expired, &sam_tc[t][ch]);
        }
    }
    qemu_register_reset(sam_tc_reset, NULL);
}

/* ---- AES engine (0x4006c000) ---- */

/*
 * ECB and CBC with 128/192/256-bit keys, encrypt and decrypt, by QEMU's own AES. Words are the block's bytes
 * in little-endian order (KEYWR0 = key bytes 0-3, as in Microchip's examples). Started by CR.START (SMOD 0)
 * or by the fourth IDATAR write (SMOD 1); DATRDY in ISR then, and the interrupt (PID 56) when enabled.
 * Other modes (OFB, CFB, CTR, GCM) are logged and give zeros.
 */
#define SAMV71_AES       0x4006c000ULL
#define SAMV71_AES_PID   56

static struct {
    uint32_t mr, imr, isr, key[8], in[4], out[4], iv[4], chain[4];
    uint32_t in_written;
    qemu_irq irq;
} sam_aes;

static void sam_aes_update_irq(void)
{
    qemu_set_irq(sam_aes.irq, (sam_aes.isr & sam_aes.imr & 1) != 0);
}

static void sam_aes_run(void)
{
    uint8_t key[32], in[16], out[16];
    unsigned bits = 128 + 64 * ((sam_aes.mr >> 10) & 3), opmod = (sam_aes.mr >> 12) & 7;
    bool enc = sam_aes.mr & 1;
    AES_KEY k;
    uint32_t pc, lr;

    if (bits > 256) {
        bits = 256;
    }
    for (int i = 0; i < 8; i++) {
        stl_le_p(key + 4 * i, sam_aes.key[i]);
    }
    for (int i = 0; i < 4; i++) {
        stl_le_p(in + 4 * i, sam_aes.in[i]);
    }
    if (opmod == 1 && enc) {            /* CBC encrypt: in ^= chain */
        for (int i = 0; i < 16; i++) {
            in[i] ^= ((uint8_t *)sam_aes.chain)[i];
        }
    }
    if (opmod > 1) {
        static bool told;
        if (!told) {
            sam_where(&pc, &lr);
            fprintf(sam_log, "AES: mode %u not modelled (MR %08x)  pc~%08x lr=%08x\n", opmod, sam_aes.mr, pc, lr);
            told = true;
        }
        memset(out, 0, sizeof(out));
    } else if (enc) {
        AES_set_encrypt_key(key, bits, &k);
        AES_encrypt(in, out, &k);
    } else {
        AES_set_decrypt_key(key, bits, &k);
        AES_decrypt(in, out, &k);
    }
    if (opmod == 1) {
        if (enc) {
            memcpy(sam_aes.chain, out, 16);
        } else {                        /* CBC decrypt: out ^= chain, chain = ciphertext in */
            for (int i = 0; i < 16; i++) {
                out[i] ^= ((uint8_t *)sam_aes.chain)[i];
            }
            for (int i = 0; i < 4; i++) {
                sam_aes.chain[i] = sam_aes.in[i];
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        sam_aes.out[i] = ldl_le_p(out + 4 * i);
    }
    sam_aes.in_written = 0;
    sam_aes.isr |= 1;   /* DATRDY */
    sam_aes_update_irq();
}

static void sam_aes_reset(void *opaque)
{
    qemu_irq irq = sam_aes.irq;
    memset(&sam_aes, 0, sizeof(sam_aes));
    sam_aes.irq = irq;
    qemu_set_irq(irq, 0);
}

static uint64_t sam_aes_read(void *opaque, hwaddr off, unsigned size)
{
    switch (off) {
    case 0x04: return sam_aes.mr;
    case 0x18: return sam_aes.imr;
    case 0x1c: return sam_aes.isr;
    case 0x50 ... 0x5c: {
        uint32_t v = sam_aes.out[(off - 0x50) / 4];
        if (off == 0x5c) {      /* reading the last output word clears DATRDY */
            sam_aes.isr &= ~1u;
            sam_aes_update_irq();
        }
        return v;
    }
    default:
        return 0;
    }
}

static void sam_aes_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    switch (off) {
    case 0x00:
        if (data & 0x100) {     /* SWRST */
            sam_aes_reset(NULL);
        }
        if (data & 1) {         /* START */
            sam_aes_run();
        }
        break;
    case 0x04: sam_aes.mr = data; break;
    case 0x10: sam_aes.imr |= data; sam_aes_update_irq(); break;
    case 0x14: sam_aes.imr &= ~data; sam_aes_update_irq(); break;
    case 0x20 ... 0x3c: sam_aes.key[(off - 0x20) / 4] = data; break;
    case 0x40 ... 0x4c:
        sam_aes.in[(off - 0x40) / 4] = data;
        sam_aes.in_written |= 1u << ((off - 0x40) / 4);
        sam_aes.isr &= ~1u;
        if (((sam_aes.mr >> 8) & 3) == 1 && sam_aes.in_written == 0xf) {  /* SMOD auto start */
            sam_aes_run();
        }
        break;
    case 0x60 ... 0x6c:
        sam_aes.iv[(off - 0x60) / 4] = data;
        sam_aes.chain[(off - 0x60) / 4] = data;
        break;
    }
}

static const MemoryRegionOps sam_aes_ops = {
    .read = sam_aes_read,
    .write = sam_aes_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_aes_init(MemoryRegion *sysmem, DeviceState *armv7m)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &sam_aes_ops, NULL, "samv71.aes", 0x100);
    memory_region_add_subregion(sysmem, SAMV71_AES, mr);
    sam_aes.irq = qdev_get_gpio_in(armv7m, SAMV71_AES_PID);
    qemu_register_reset(sam_aes_reset, NULL);
}

/* ---- PIO (ports A-E) ---- */

/*
 * Output pins follow SODR/CODR/ODSR and OER/ODR; each change of a driven pin is logged ("PIN PA5 -> 1") and
 * sent over the link. Input pins come from the rule file (a rule on PIO_PDSR sets their start levels) and from
 * the link ('I' messages). A change of an input pin sets its ISR bit and raises the port's interrupt when
 * enabled in IMR (both edges: the edge and level selection registers are not modelled). Other registers keep
 * the last value written.
 */
#define SAMV71_PIO_BASE  0x400e0e00ULL

typedef struct {
    uint32_t osr, odsr, mdsr, in, imr, isr, driven;
    qemu_irq irq;
} SamPio;

static SamPio sam_pio[5];
static const int sam_pio_pid[5] = { 10, 11, 12, 16, 17 };
static void sam_link_pin(int port, int pin, int level);

/*
 * Pin levels. A multi-drive (open-drain, MDER) output only pulls low: it reads 0 while driven low, else the
 * outside level, as an I2C line does (the outside level of an unmodelled chip is 0: it answers ACK).
 */
static uint32_t sam_pio_level(SamPio *p)
{
    uint32_t push = p->osr & ~p->mdsr, od = p->osr & p->mdsr;
    return (p->odsr & push) | (p->odsr & p->in & od) | (p->in & ~p->osr);
}

static void sam_pio_update(int port)
{
    SamPio *p = &sam_pio[port];
    uint32_t drv = p->odsr & p->osr, changed = (drv ^ p->driven) & p->osr, pc, lr;

    if (changed) {
        sam_where(&pc, &lr);
        for (int i = 0; i < 32; i++) {
            if (changed & (1u << i)) {
                fprintf(sam_log, "PIN P%c%d -> %d  pc~%08x lr=%08x\n", 'A' + port, i, (drv >> i) & 1, pc, lr);
                sam_link_pin(port, i, (drv >> i) & 1);
            }
        }
    }
    p->driven = drv;
    qemu_set_irq(p->irq, (p->isr & p->imr) != 0);
}

static void sam_pio_set_input(int port, uint32_t mask, uint32_t value)
{
    SamPio *p = &sam_pio[port];
    uint32_t changed = (p->in ^ value) & mask;

    p->in = (p->in & ~mask) | (value & mask);
    if (changed) {
        fprintf(sam_log, "INPUT P%c mask %08x = %08x\n", 'A' + port, mask, value & mask);
    }
    p->isr |= changed & ~p->osr;
    sam_pio_update(port);
}

static uint64_t sam_pio_read(void *opaque, hwaddr off, unsigned size)
{
    int port = off / 0x200;
    SamPio *p = &sam_pio[port];
    hwaddr reg = off % 0x200;
    uint32_t v;

    switch (reg) {
    case 0x18: return p->osr;
    case 0x38: return p->odsr;
    case 0x3c: return sam_pio_level(p);
    case 0x48: return p->imr;
    case 0x58: return p->mdsr;
    case 0x4c:
        v = p->isr;
        p->isr = 0;
        sam_pio_update(port);
        return v;
    default:
        return sam_regs_read(NULL, SAMV71_PIO_BASE + off - SAMV71_REGS_BASE, size);
    }
}

static void sam_pio_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    int port = off / 0x200;
    SamPio *p = &sam_pio[port];

    switch (off % 0x200) {
    case 0x10: p->osr |= data; break;
    case 0x14: p->osr &= ~data; break;
    case 0x30: p->odsr |= data; break;
    case 0x34: p->odsr &= ~data; break;
    case 0x38: p->odsr = data; break;
    case 0x40: p->imr |= data; break;
    case 0x44: p->imr &= ~data; break;
    case 0x50: p->mdsr |= data; break;
    case 0x54: p->mdsr &= ~data; break;
    }
    sam_regs_write(NULL, SAMV71_PIO_BASE + off - SAMV71_REGS_BASE, data, size);
    sam_pio_update(port);
}

static const MemoryRegionOps sam_pio_ops = {
    .read = sam_pio_read,
    .write = sam_pio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_pio_reset(void *opaque)
{
    for (int i = 0; i < 5; i++) {
        sam_pio[i].osr = sam_pio[i].odsr = sam_pio[i].mdsr = sam_pio[i].imr = sam_pio[i].isr = 0;
        sam_pio[i].driven = 0;
        qemu_set_irq(sam_pio[i].irq, 0);
    }
}

/* ---- XDMAC (24 channels) ---- */

/*
 * Single microblocks (CUBC data units of DWIDTH, fixed or incrementing addresses): memory-to-memory transfers
 * run at once when the channel is enabled; peripheral transfers move one unit per request from a modelled
 * peripheral (sam_xdmac_tx, sam_xdmac_rx). The end of the microblock disables the channel and sets BIS and
 * LIS. Linked lists (CNDC.NDE) are logged and not followed.
 */
#define SAMV71_XDMAC      0x40078000ULL
#define SAMV71_XDMAC_PID  58
#define SAMV71_XDMAC_CH   24

typedef struct {
    uint32_t cim, cis, csa, cda, cnda, cndc, cubc, cbc, cc, cds, csus, cdus;
    uint32_t sa, da, remain;
} SamXdmacCh;

static struct {
    uint32_t gim, gs;
    SamXdmacCh ch[SAMV71_XDMAC_CH];
    qemu_irq irq;
} sam_xdmac;

static void sam_xdmac_update_irq(void)
{
    bool level = false;

    for (int i = 0; i < SAMV71_XDMAC_CH; i++) {
        if ((sam_xdmac.gim & (1u << i)) && (sam_xdmac.ch[i].cis & sam_xdmac.ch[i].cim)) {
            level = true;
        }
    }
    qemu_set_irq(sam_xdmac.irq, level);
}

static unsigned sam_xdmac_width(SamXdmacCh *c)
{
    return 1u << ((c->cc >> 11) & 3);
}

static void sam_xdmac_done(int n)
{
    sam_xdmac.gs &= ~(1u << n);
    sam_xdmac.ch[n].cis |= 0x3;     /* BIS, LIS */
    sam_xdmac_update_irq();
}

static void sam_xdmac_step(SamXdmacCh *c, unsigned w)
{
    if (((c->cc >> 16) & 3) == 1) {
        c->sa += w;
    }
    if (((c->cc >> 18) & 3) == 1) {
        c->da += w;
    }
}

static void sam_xdmac_enable(int n)
{
    SamXdmacCh *c = &sam_xdmac.ch[n];
    uint32_t pc, lr;

    c->sa = c->csa;
    c->da = c->cda;
    c->remain = c->cubc & 0xffffff;
    sam_xdmac.gs |= 1u << n;
    {
        static int told[SAMV71_XDMAC_CH];
        if (told[n] < 4) {
            told[n]++;
            sam_where(&pc, &lr);
            fprintf(sam_log, "XDMAC ch%d on: %s perid %u, %08x -> %08x, %u units of %u (CC %08x)%s  pc~%08x\n",
                    n, (c->cc & 1) ? ((c->cc & 0x10) ? "mem->per" : "per->mem") : "mem->mem",
                    (c->cc >> 24) & 0x7f, c->csa, c->cda, c->remain, sam_xdmac_width(c), c->cc,
                    told[n] == 4 ? " (no more logged)" : "", pc);
        }
    }
    if (c->cndc & 1) {
        static bool told;
        if (!told) {
            sam_where(&pc, &lr);
            fprintf(sam_log, "XDMAC ch%d: linked list not modelled (CNDC %x)  pc~%08x lr=%08x\n", n, c->cndc, pc, lr);
            told = true;
        }
    }
    if (!(c->cc & 1)) {         /* memory to memory: now */
        unsigned w = sam_xdmac_width(c);
        uint8_t buf[4];
        while (c->remain) {
            address_space_read(&address_space_memory, c->sa, MEMTXATTRS_UNSPECIFIED, buf, w);
            address_space_write(&address_space_memory, c->da, MEMTXATTRS_UNSPECIFIED, buf, w);
            sam_xdmac_step(c, w);
            c->remain--;
        }
        sam_xdmac_done(n);
    }
}

static int sam_xdmac_find(int perid, bool to_peripheral)
{
    for (int i = 0; i < SAMV71_XDMAC_CH; i++) {
        SamXdmacCh *c = &sam_xdmac.ch[i];
        if ((sam_xdmac.gs & (1u << i)) && (c->cc & 1) && ((c->cc >> 24) & 0x7f) == perid &&
            !!(c->cc & 0x10) == to_peripheral && c->remain) {
            return i;
        }
    }
    return -1;
}

/* A peripheral wants data to send: true and *val when a channel gives it. */
static bool sam_xdmac_tx(int perid, uint32_t *val)
{
    int n = sam_xdmac_find(perid, true);
    SamXdmacCh *c;
    uint8_t buf[4] = { 0 };

    if (n < 0) {
        return false;
    }
    c = &sam_xdmac.ch[n];
    address_space_read(&address_space_memory, c->sa, MEMTXATTRS_UNSPECIFIED, buf, sam_xdmac_width(c));
    *val = ldl_le_p(buf);
    sam_xdmac_step(c, sam_xdmac_width(c));
    if (--c->remain == 0) {
        sam_xdmac_done(n);
    }
    return true;
}

/* A peripheral received data: true when a channel took it. */
static bool sam_xdmac_rx(int perid, uint32_t val)
{
    int n = sam_xdmac_find(perid, false);
    SamXdmacCh *c;
    uint8_t buf[4];

    if (n < 0) {
        return false;
    }
    c = &sam_xdmac.ch[n];
    stl_le_p(buf, val);
    address_space_write(&address_space_memory, c->da, MEMTXATTRS_UNSPECIFIED, buf, sam_xdmac_width(c));
    sam_xdmac_step(c, sam_xdmac_width(c));
    if (--c->remain == 0) {
        sam_xdmac_done(n);
    }
    return true;
}

static uint64_t sam_xdmac_read(void *opaque, hwaddr off, unsigned size)
{
    if (off >= 0x50 && off < 0x50 + 0x40 * SAMV71_XDMAC_CH) {
        int n = (off - 0x50) / 0x40;
        SamXdmacCh *c = &sam_xdmac.ch[n];
        uint32_t v;
        switch ((off - 0x50) % 0x40) {
        case 0x08: return c->cim;
        case 0x0c:
            v = c->cis;
            c->cis = 0;
            sam_xdmac_update_irq();
            return v;
        case 0x10: return c->csa;
        case 0x14: return c->cda;
        case 0x18: return c->cnda;
        case 0x1c: return c->cndc;
        case 0x20: return (sam_xdmac.gs & (1u << n)) ? c->remain : c->cubc;
        case 0x24: return c->cbc;
        case 0x28: return c->cc;
        default:   return 0;
        }
    }
    switch (off) {
    case 0x14: return sam_xdmac.gim;
    case 0x18: {
        uint32_t v = 0;
        for (int i = 0; i < SAMV71_XDMAC_CH; i++) {
            if (sam_xdmac.ch[i].cis & sam_xdmac.ch[i].cim) {
                v |= 1u << i;
            }
        }
        return v;
    }
    case 0x24: return sam_xdmac.gs;
    default:   return sam_regs_read(NULL, SAMV71_XDMAC + off - SAMV71_REGS_BASE, size);
    }
}

static void sam_xdmac_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    sam_regs_write(NULL, SAMV71_XDMAC + off - SAMV71_REGS_BASE, data, size);
    if (off >= 0x50 && off < 0x50 + 0x40 * SAMV71_XDMAC_CH) {
        int n = (off - 0x50) / 0x40;
        SamXdmacCh *c = &sam_xdmac.ch[n];
        switch ((off - 0x50) % 0x40) {
        case 0x00: c->cim |= data; break;
        case 0x04: c->cim &= ~data; break;
        case 0x10: c->csa = data; break;
        case 0x14: c->cda = data; break;
        case 0x18: c->cnda = data; break;
        case 0x1c: c->cndc = data; break;
        case 0x20: c->cubc = data; break;
        case 0x24: c->cbc = data; break;
        case 0x28: c->cc = data; break;
        case 0x2c: c->cds = data; break;
        case 0x30: c->csus = data; break;
        case 0x34: c->cdus = data; break;
        }
        sam_xdmac_update_irq();
        return;
    }
    switch (off) {
    case 0x0c: sam_xdmac.gim |= data; break;
    case 0x10: sam_xdmac.gim &= ~data; break;
    case 0x1c:
        for (int i = 0; i < SAMV71_XDMAC_CH; i++) {
            if (data & (1u << i)) {
                sam_xdmac_enable(i);
            }
        }
        break;
    case 0x20: sam_xdmac.gs &= ~data; break;
    }
    sam_xdmac_update_irq();
}

static const MemoryRegionOps sam_xdmac_ops = {
    .read = sam_xdmac_read,
    .write = sam_xdmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_xdmac_reset(void *opaque)
{
    qemu_irq irq = sam_xdmac.irq;
    memset(&sam_xdmac, 0, sizeof(sam_xdmac));
    sam_xdmac.irq = irq;
    qemu_set_irq(irq, 0);
}

/* ---- SPI0 and SPI1, slave mode ---- */

/*
 * The SoC is the master. sam_spi_frame() shifts a frame through: each byte out comes from an XDMAC channel
 * on the TX request line, else TDR when written since the last byte (else the last byte again: UNDES); each
 * byte in goes to an XDMAC channel on the RX request line, else RDR (RDRF; OVRES when not read). The end of
 * the frame (NSS going high) sets NSSR. Master mode is not modelled.
 */
#define SAMV71_SPI_SR_RDRF   0x001
#define SAMV71_SPI_SR_TDRE   0x002
#define SAMV71_SPI_SR_OVRES  0x008
#define SAMV71_SPI_SR_NSSR   0x100
#define SAMV71_SPI_SR_TXEMP  0x200
#define SAMV71_SPI_SR_UNDES  0x400
#define SAMV71_SPI_SR_SPIENS 0x10000

typedef struct {
    hwaddr base;
    int pid, tx_perid, rx_perid;
    uint32_t mr, sr, imr, rdr, tdr;
    qemu_irq irq;
} SamSpi;

static SamSpi sam_spi[2] = {
    { .base = 0x40008000, .pid = 21, .tx_perid = 1, .rx_perid = 2 },
    { .base = 0x40058000, .pid = 42, .tx_perid = 3, .rx_perid = 4 },
};

static void sam_spi_update_irq(SamSpi *s)
{
    qemu_set_irq(s->irq, (s->sr & s->imr & 0x7ff) != 0);
}

static void sam_spi_frame(SamSpi *s, const uint8_t *in, uint8_t *out, int n)
{
    static int told;
    bool tx_dma = sam_xdmac_find(s->tx_perid, true) >= 0, rx_dma = sam_xdmac_find(s->rx_perid, false) >= 0;

    if (told < 20) {
        told++;
        fprintf(sam_log, "SPI frame %d: SR %05x MR %x, DMA tx %d rx %d\n", told, s->sr, s->mr, tx_dma, rx_dma);
    }
    for (int i = 0; i < n; i++) {
        uint32_t v;
        if (sam_xdmac_tx(s->tx_perid, &v)) {
            s->tdr = v;
        } else if (!(s->sr & SAMV71_SPI_SR_TDRE)) {
            s->sr |= SAMV71_SPI_SR_TDRE;
        } else {
            s->sr |= SAMV71_SPI_SR_UNDES;
        }
        out[i] = s->tdr;
        if (!sam_xdmac_rx(s->rx_perid, in[i])) {
            if (s->sr & SAMV71_SPI_SR_RDRF) {
                s->sr |= SAMV71_SPI_SR_OVRES;
            }
            s->rdr = in[i];
            s->sr |= SAMV71_SPI_SR_RDRF;
        }
    }
    s->sr |= SAMV71_SPI_SR_NSSR | SAMV71_SPI_SR_TXEMP;
    sam_spi_update_irq(s);
}

static uint64_t sam_spi_read(void *opaque, hwaddr off, unsigned size)
{
    SamSpi *s = opaque;
    uint32_t v;

    switch (off) {
    case 0x04: return s->mr;
    case 0x08:
        s->sr &= ~SAMV71_SPI_SR_RDRF;
        sam_spi_update_irq(s);
        return s->rdr;
    case 0x10:
        v = s->sr;
        s->sr &= ~(SAMV71_SPI_SR_OVRES | SAMV71_SPI_SR_NSSR | SAMV71_SPI_SR_UNDES | 0x4);
        sam_spi_update_irq(s);
        return v;
    case 0x1c: return s->imr;
    default:   return sam_regs_read(NULL, s->base + off - SAMV71_REGS_BASE, size);
    }
}

static void sam_spi_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    SamSpi *s = opaque;

    sam_regs_write(NULL, s->base + off - SAMV71_REGS_BASE, data, size);
    switch (off) {
    case 0x00:
        if (data & 0x80) {          /* SWRST */
            s->mr = s->imr = 0;
            s->sr = SAMV71_SPI_SR_TDRE | SAMV71_SPI_SR_TXEMP;
        }
        if (data & 1) {
            s->sr |= SAMV71_SPI_SR_SPIENS;
        }
        if (data & 2) {
            s->sr &= ~SAMV71_SPI_SR_SPIENS;
        }
        break;
    case 0x04: s->mr = data; break;
    case 0x0c:
        s->tdr = data & 0xffff;
        s->sr &= ~(SAMV71_SPI_SR_TDRE | SAMV71_SPI_SR_TXEMP);
        break;
    case 0x14: s->imr |= data; break;
    case 0x18: s->imr &= ~data; break;
    }
    sam_spi_update_irq(s);
}

static const MemoryRegionOps sam_spi_ops = {
    .read = sam_spi_read,
    .write = sam_spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_spi_reset(void *opaque)
{
    for (int i = 0; i < 2; i++) {
        SamSpi *s = &sam_spi[i];
        s->mr = s->imr = s->rdr = s->tdr = 0;
        s->sr = SAMV71_SPI_SR_TDRE | SAMV71_SPI_SR_TXEMP;
        qemu_set_irq(s->irq, 0);
    }
}

/* ---- MCAN0 and MCAN1 (CAN to the car) ---- */

/*
 * Frames come from the link ('C' messages) and go through the standard ID filters (SIDFC; classic, range and
 * dual filters; to FIFO 0, FIFO 1 or a dedicated RX buffer; non-matching frames by GFC.ANFS) into the message
 * RAM, whose upper address bits are MATRIX CCFG_CAN0 / CCFG_SYSIO bits 31:16 (0x2040 when not written). Frames
 * the MCU sends (TXBAR) go out over the link and complete at once (TXBTO, IR.TC). Elements carry 8 data bytes;
 * extended IDs, CAN FD and timestamps are not modelled. Other registers keep the last value written.
 */
#define SAMV71_CCFG_CAN0  0x40088110ULL
#define SAMV71_CCFG_SYSIO 0x40088114ULL

typedef struct {
    hwaddr base;
    int bus;
    uint32_t ir, ie, ils, ile, ndat[2], f0put, f0get, f0fill, f1put, f1get, f1fill, txbto, txbrp;
    qemu_irq irq[2];
    QEMUTimer *tx_timer;                /* ends the pending transmissions (TXBRP) one frame time after the request */
} SamCan;

static SamCan sam_can[2] = {
    { .base = 0x40030000, .bus = 0 },
    { .base = 0x40034000, .bus = 1 },
};
static void sam_link_can(int bus, uint32_t id, int dlc, const uint8_t *data);

static uint32_t sam_can_reg(SamCan *c, hwaddr off)
{
    return sam_reg(c->base + off)->val;
}

static hwaddr sam_can_ram(SamCan *c, uint32_t off)
{
    uint32_t hi = (c->bus ? sam_reg(SAMV71_CCFG_SYSIO) : sam_reg(SAMV71_CCFG_CAN0))->val >> 16;
    return ((hwaddr)(hi ? hi : 0x2040) << 16) + (off & 0xfffc);
}

static void sam_can_update_irq(SamCan *c)
{
    uint32_t act = c->ir & c->ie;
    qemu_set_irq(c->irq[0], (c->ile & 1) && (act & ~c->ils));
    qemu_set_irq(c->irq[1], (c->ile & 2) && (act & c->ils));
}

static void sam_can_store(SamCan *c, hwaddr at, uint32_t id, int dlc, const uint8_t *data, int fidx, bool anmf)
{
    uint8_t el[16] = { 0 };

    stl_le_p(el, (id & 0x7ff) << 18);
    stl_le_p(el + 4, ((dlc & 0xf) << 16) | ((fidx & 0x7f) << 24) | (anmf ? 1u << 31 : 0));
    memcpy(el + 8, data, 8);
    address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, el, sizeof(el));
}

/* Store in FIFO 0 or 1; false when the FIFO is full or not configured. */
static bool sam_can_fifo(SamCan *c, int f, uint32_t id, int dlc, const uint8_t *data, int fidx, bool anmf)
{
    uint32_t cfg = sam_can_reg(c, f ? 0xb0 : 0xa0), size = (cfg >> 16) & 0x7f;
    uint32_t *put = f ? &c->f1put : &c->f0put, *fill = f ? &c->f1fill : &c->f0fill;
    uint32_t esz = 16;

    if (!size) {
        return false;
    }
    if (*fill >= size) {
        c->ir |= f ? (1u << 7) : (1u << 3);     /* RF1L / RF0L: message lost */
        return false;
    }
    sam_can_store(c, sam_can_ram(c, (cfg & 0xfffc) + *put * esz), id, dlc, data, fidx, anmf);
    *put = (*put + 1) % size;
    (*fill)++;
    c->ir |= f ? (1u << 4) : 1u;                /* RF1N / RF0N: new message */
    if (*fill == size) {
        c->ir |= f ? (1u << 6) : (1u << 2);     /* RF1F / RF0F: full */
    }
    return true;
}

/* A frame from the car: through the filters into the message RAM. */
static void sam_can_receive(SamCan *c, uint32_t id, int dlc, const uint8_t *data)
{
    uint32_t sidfc = sam_can_reg(c, 0x84), lss = (sidfc >> 16) & 0xff, gfc = sam_can_reg(c, 0x80);

    if (sam_can_reg(c, 0x18) & 1) {         /* CCCR.INIT: not on the bus */
        return;
    }
    for (uint32_t i = 0; i < lss; i++) {
        uint8_t b[4];
        uint32_t w, sft, sfec, id1, id2;
        bool hit;

        address_space_read(&address_space_memory, sam_can_ram(c, (sidfc & 0xfffc) + 4 * i),
                           MEMTXATTRS_UNSPECIFIED, b, 4);
        w = ldl_le_p(b);
        sft = w >> 30;
        sfec = (w >> 27) & 7;
        id1 = (w >> 16) & 0x7ff;
        id2 = w & 0x7ff;
        if (sfec == 7) {
            hit = id == id1;            /* to a dedicated RX buffer: SFID1 exactly */
        } else if (sft == 0) {
            hit = id >= id1 && id <= id2;
        } else if (sft == 1) {
            hit = id == id1 || id == id2;
        } else if (sft == 2) {
            hit = (id & id2) == (id1 & id2);
        } else {
            hit = false;
        }
        if (!hit) {
            continue;
        }
        switch (sfec) {
        case 0:
            continue;
        case 3:
            return;                     /* reject */
        case 7: {
            uint32_t idx = id2 & 0x3f;
            sam_can_store(c, sam_can_ram(c, (sam_can_reg(c, 0xac) & 0xfffc) + idx * 16), id, dlc, data, i, false);
            c->ndat[idx / 32] |= 1u << (idx % 32);
            c->ir |= 1u << 19;          /* DRX */
            sam_can_update_irq(c);
            return;
        }
        default:
            sam_can_fifo(c, (sfec == 2 || sfec == 6) ? 1 : 0, id, dlc, data, i, false);
            sam_can_update_irq(c);
            return;
        }
    }
    switch ((gfc >> 4) & 3) {           /* ANFS: frames no filter took */
    case 0: sam_can_fifo(c, 0, id, dlc, data, 0, true); break;
    case 1: sam_can_fifo(c, 1, id, dlc, data, 0, true); break;
    }
    sam_can_update_irq(c);
}

/*
 * TXBAR: as on the chip, an add request is taken at once (TXBAR reads 0) and the buffer is pending (TXBRP) until
 * its frame is on the bus. The stock firmware sets a buffer's request with a read-modify-write of TXBAR and then
 * checks TXBAR | TXBRP for its bit, so TXBAR must not read back old requests (they would be sent again) and TXBRP
 * must show the new one. A request for a buffer still pending is ignored, and a new request clears its TXBTO.
 * The frame time is fixed at that of an 8-byte standard frame on MCAN0: 111 bits with the interframe space, at the
 * 100 kbit/s the firmware sets (NBTP 0x06090e03 on the 20 MHz CAN clock). Pending buffers go out together.
 */
#define SAM_CAN_FRAME_NS 1110000

static void sam_can_tx_done(void *opaque)
{
    SamCan *c = opaque;
    uint32_t tbsa = sam_can_reg(c, 0xc0) & 0xfffc;

    for (int n = 0; n < 32; n++) {
        uint8_t el[16];
        uint32_t w0, id;
        int dlc;

        if (!(c->txbrp & (1u << n))) {
            continue;
        }
        address_space_read(&address_space_memory, sam_can_ram(c, tbsa + n * 16), MEMTXATTRS_UNSPECIFIED, el, 16);
        w0 = ldl_le_p(el);
        id = (w0 & (1u << 30)) ? (w0 & 0x1fffffff) | 0x80000000u : (w0 >> 18) & 0x7ff;
        dlc = (ldl_le_p(el + 4) >> 16) & 0xf;
        sam_link_can(c->bus, id, dlc, el + 8);
        c->txbto |= 1u << n;
        c->ir |= 1u << 9;               /* TC */
    }
    c->txbrp = 0;
    sam_can_update_irq(c);
}

static void sam_can_transmit(SamCan *c, uint32_t bits)
{
    bits &= ~c->txbrp;
    if (!bits) {
        return;
    }
    c->txbto &= ~bits;                  /* a new request clears the buffer's "transmission occurred" */
    c->txbrp |= bits;
    if (!timer_pending(c->tx_timer)) {
        timer_mod(c->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SAM_CAN_FRAME_NS);
    }
}

static uint64_t sam_can_read(void *opaque, hwaddr off, unsigned size)
{
    SamCan *c = opaque;
    uint32_t v;

    switch (off) {
    case 0x18:
        v = sam_can_reg(c, 0x18);       /* CCCR: clock stop acknowledged (CSA) at once when requested (CSR) */
        return (v & 0x10) ? v | 0x08 | 0x01 : v & ~0x08u;
    case 0x50: return c->ir;
    case 0x54: return c->ie;
    case 0x58: return c->ils;
    case 0x5c: return c->ile;
    case 0x98: return c->ndat[0];
    case 0x9c: return c->ndat[1];
    case 0xa4: return c->f0fill | (c->f0get << 8) | (c->f0put << 16);
    case 0xb4: return c->f1fill | (c->f1get << 8) | (c->f1put << 16);
    case 0xc4: return 1u << 0;          /* TXFQS: one free element */
    case 0xcc: return c->txbrp;
    case 0xd0: return 0;                /* TXBAR: requests are taken at once (see sam_can_tx_done) */
    case 0xd8: return c->txbto;
    default:   return sam_regs_read(NULL, c->base + off - SAMV71_REGS_BASE, size);
    }
}

static void sam_can_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    SamCan *c = opaque;

    sam_regs_write(NULL, c->base + off - SAMV71_REGS_BASE, data, size);
    switch (off) {
    case 0x50: c->ir &= ~data; break;
    case 0x54: c->ie = data; break;
    case 0x58: c->ils = data; break;
    case 0x5c: c->ile = data; break;
    case 0x98: c->ndat[0] &= ~data; break;
    case 0x9c: c->ndat[1] &= ~data; break;
    case 0xa8: {                        /* RXF0A: everything up to this index read */
        uint32_t size0 = (sam_can_reg(c, 0xa0) >> 16) & 0x7f;
        if (size0) {
            c->f0get = (data + 1) % size0;
            c->f0fill = (c->f0put + size0 - c->f0get) % size0;
        }
        break;
    }
    case 0xb8: {
        uint32_t size1 = (sam_can_reg(c, 0xb0) >> 16) & 0x7f;
        if (size1) {
            c->f1get = (data + 1) % size1;
            c->f1fill = (c->f1put + size1 - c->f1get) % size1;
        }
        break;
    }
    case 0xd0: sam_can_transmit(c, data); break;
    }
    sam_can_update_irq(c);
}

static const MemoryRegionOps sam_can_ops = {
    .read = sam_can_read,
    .write = sam_can_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sam_can_reset(void *opaque)
{
    for (int i = 0; i < 2; i++) {
        SamCan *c = &sam_can[i];
        c->ir = c->ie = c->ils = c->ile = c->ndat[0] = c->ndat[1] = 0;
        c->f0put = c->f0get = c->f0fill = c->f1put = c->f1get = c->f1fill = c->txbto = c->txbrp = 0;
        if (c->tx_timer) {
            timer_del(c->tx_timer);
        }
        sam_can_update_irq(c);
    }
}

static void sam_can_init(MemoryRegion *sysmem, DeviceState *armv7m)
{
    static const int pid[2][2] = { { 35, 36 }, { 37, 38 } };

    for (int i = 0; i < 2; i++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);
        memory_region_init_io(mr, NULL, &sam_can_ops, &sam_can[i], "samv71.mcan", 0x100);
        memory_region_add_subregion(sysmem, sam_can[i].base, mr);
        sam_can[i].irq[0] = qdev_get_gpio_in(armv7m, pid[i][0]);
        sam_can[i].irq[1] = qdev_get_gpio_in(armv7m, pid[i][1]);
        sam_can[i].tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sam_can_tx_done, &sam_can[i]);
    }
    qemu_register_reset(sam_can_reset, NULL);
}

/* ---- The link to the SoC side (chardev "mculink") ---- */

/*
 * A byte stream to a bridge outside QEMU (mcu-link.py), for the SPI link to the DRA7:
 *   bridge -> QEMU   'X' n data[n]          a frame of n bytes on the link's SPI (SAMV71_LINK_SPI, default 1)
 *                    'I' port mask[4] val[4] input pins of PIO port 0-4 (A-E), little-endian
 *                    'C' bus id[4] dlc data[8]  a CAN frame from the car on MCAN0/1 (standard IDs)
 *   QEMU -> bridge   'X' n data[n]          the bytes the MCU shifted out during that frame
 *                    'P' port pin level     a driven output pin changed
 *                    'C' bus id[4] dlc data[8]  a CAN frame the MCU sent (bit 31 of id: extended)
 */
static CharFrontend sam_link;
static bool sam_link_on;
static uint8_t sam_link_buf[300];
static int sam_link_len;
static SamSpi *sam_link_spi = &sam_spi[1];

static void sam_link_can(int bus, uint32_t id, int dlc, const uint8_t *data)
{
    uint8_t m[15] = { 'C', bus };

    stl_le_p(m + 2, id);
    m[6] = dlc;
    memcpy(m + 7, data, 8);
    if (sam_link_on) {
        qemu_chr_fe_write_all(&sam_link, m, sizeof(m));
    } else {
        static int told;
        if (told++ < 20) {
            fprintf(sam_log, "CAN%d TX %03x [%d] %02x %02x %02x %02x %02x %02x %02x %02x\n", bus, id, dlc,
                    data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7]);
        }
    }
}

static void sam_link_pin(int port, int pin, int level)
{
    uint8_t m[4] = { 'P', port, pin, level };

    if (sam_link_on) {
        qemu_chr_fe_write_all(&sam_link, m, sizeof(m));
    }
}

/*
 * A frame waits until the MCU has its RX DMA armed again (checked every 50 us of emulated time, for at most
 * 20 ms): the real SoC leaves gaps between frames that the MCU's interrupt handler re-arms in, while the
 * bridge's frames arrive back to back.
 */
static QEMUTimer *sam_link_timer;
static int64_t sam_link_since;
static void sam_link_process(void);

static void sam_link_retry(void *opaque)
{
    sam_link_process();
}

static int sam_link_can_read(void *opaque)
{
    return sizeof(sam_link_buf) - sam_link_len;
}

static void sam_link_read(void *opaque, const uint8_t *buf, int size)
{
    memcpy(sam_link_buf + sam_link_len, buf, size);
    sam_link_len += size;
    sam_link_process();
}

static void sam_link_process(void)
{
    for (;;) {
        int used = 0;
        if (sam_link_len >= 2 && sam_link_buf[0] == 'X' && sam_link_len >= 2 + sam_link_buf[1]) {
            uint8_t out[258];
            int n = sam_link_buf[1];
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            if (sam_xdmac_find(sam_link_spi->rx_perid, false) < 0) {
                if (!sam_link_since) {
                    sam_link_since = now;
                }
                if (now - sam_link_since < 20 * SCALE_MS) {
                    timer_mod(sam_link_timer, now + 50 * SCALE_US);
                    return;
                }
            }
            sam_link_since = 0;
            out[0] = 'X';
            out[1] = n;
            sam_spi_frame(sam_link_spi, sam_link_buf + 2, out + 2, n);
            qemu_chr_fe_write_all(&sam_link, out, n + 2);
            used = n + 2;
        } else if (sam_link_len >= 10 && sam_link_buf[0] == 'I') {
            if (sam_link_buf[1] < 5) {
                sam_pio_set_input(sam_link_buf[1], ldl_le_p(sam_link_buf + 2), ldl_le_p(sam_link_buf + 6));
            }
            used = 10;
        } else if (sam_link_len >= 15 && sam_link_buf[0] == 'C') {
            uint8_t data[8];
            memcpy(data, sam_link_buf + 7, 8);
            sam_can_receive(&sam_can[sam_link_buf[1] & 1], ldl_le_p(sam_link_buf + 2) & 0x7ff, sam_link_buf[6], data);
            used = 15;
        } else if (sam_link_len >= 1 && sam_link_buf[0] != 'X' && sam_link_buf[0] != 'I' && sam_link_buf[0] != 'C') {
            fprintf(sam_log, "LINK: unknown message %02x\n", sam_link_buf[0]);
            used = 1;
        }
        if (!used) {
            break;
        }
        memmove(sam_link_buf, sam_link_buf + used, sam_link_len - used);
        sam_link_len -= used;
    }
}

static void sam_periph_init(MemoryRegion *sysmem, DeviceState *armv7m)
{
    MemoryRegion *mr;
    const char *spi = getenv("SAMV71_LINK_SPI");
    Chardev *chr = qemu_chr_find("mculink");

    mr = g_new(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &sam_pio_ops, NULL, "samv71.pio", 5 * 0x200);
    memory_region_add_subregion(sysmem, SAMV71_PIO_BASE, mr);
    for (int i = 0; i < 5; i++) {
        SamReg *r = sam_reg(SAMV71_PIO_BASE + i * 0x200 + 0x3c);    /* start levels: the PDSR rule */
        sam_pio[i].in = r->force & r->mask;
        sam_pio[i].irq = qdev_get_gpio_in(armv7m, sam_pio_pid[i]);
    }

    mr = g_new(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &sam_xdmac_ops, NULL, "samv71.xdmac", 0x1000);
    memory_region_add_subregion(sysmem, SAMV71_XDMAC, mr);
    sam_xdmac.irq = qdev_get_gpio_in(armv7m, SAMV71_XDMAC_PID);

    for (int i = 0; i < 2; i++) {
        mr = g_new(MemoryRegion, 1);
        memory_region_init_io(mr, NULL, &sam_spi_ops, &sam_spi[i], "samv71.spi", 0x100);
        memory_region_add_subregion(sysmem, sam_spi[i].base, mr);
        sam_spi[i].irq = qdev_get_gpio_in(armv7m, sam_spi[i].pid);
    }

    sam_can_init(sysmem, armv7m);
    qemu_register_reset(sam_pio_reset, NULL);
    qemu_register_reset(sam_xdmac_reset, NULL);
    qemu_register_reset(sam_spi_reset, NULL);

    if (spi) {
        sam_link_spi = &sam_spi[atoi(spi) ? 1 : 0];
    }
    if (chr) {
        sam_link_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sam_link_retry, NULL);
        qemu_chr_fe_init(&sam_link, chr, &error_fatal);
        qemu_chr_fe_set_handlers(&sam_link, sam_link_can_read, sam_link_read, NULL, NULL, NULL, NULL, true);
        sam_link_on = true;
        fprintf(sam_log, "# link to the SoC on chardev mculink, SPI%d\n", (int)(sam_link_spi - sam_spi));
    }
}

/* ---- Machine ---- */

static void samv71_lite_init(MachineState *ms)
{
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *alias = g_new(MemoryRegion, 1), *sram = g_new(MemoryRegion, 1);
    MemoryRegion *regs = g_new(MemoryRegion, 1), *eefc = g_new(MemoryRegion, 1);
    const char *log = getenv("SAMV71_LOG"), *rules = getenv("SAMV71_REGS"), *uart = getenv("SAMV71_UART");
    const char *max_resets = getenv("SAMV71_MAX_RESETS");
    Clock *cpuclk, *refclk;
    DeviceState *armv7m;

    sam_log = log ? fopen(log, "w") : stderr;
    sam_uart = uart ? fopen(uart, "w") : sam_log;
    if (!sam_log || !sam_uart) {
        error_report("samv71-lite: cannot write SAMV71_LOG or SAMV71_UART");
        exit(1);
    }
    setvbuf(sam_log, NULL, _IOLBF, 0);
    sam_regs = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    if (rules) {
        sam_load_rules(rules);
    }
    sam_max_resets = max_resets ? atoi(max_resets) : 0;
    sam_wdt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sam_wdt_expired, NULL);
    qemu_register_reset(sam_machine_reset, NULL);
    qemu_register_reset(sam_flash_reset, NULL);

    /* Flash: reads straight from memory, writes go to the page latch. */
    memory_region_init_rom_device(&sam_flash, NULL, &sam_flash_ops, NULL, "samv71.flash",
                                  SAMV71_FLASH_SIZE, &error_fatal);
    sam_flash_mem = memory_region_get_ram_ptr(&sam_flash);
    memset(sam_flash_mem, 0xff, SAMV71_FLASH_SIZE);
    memset(sam_latch, 0xff, sizeof(sam_latch));
    memset(sam_usig, 0xff, sizeof(sam_usig));
    if (!ms->kernel_filename) {
        error_report("samv71-lite: give the firmware with -kernel radio.bin");
        exit(1);
    } else {
        gchar *data;
        gsize len;
        if (!g_file_get_contents(ms->kernel_filename, &data, &len, NULL) || len > SAMV71_FLASH_SIZE) {
            error_report("samv71-lite: cannot load %s (at most 1 MB)", ms->kernel_filename);
            exit(1);
        }
        memcpy(sam_flash_mem, data, len);
        g_free(data);
    }
    memory_region_add_subregion(sysmem, SAMV71_FLASH_BASE, &sam_flash);
    memory_region_init_alias(alias, NULL, "samv71.boot", &sam_flash, 0, SAMV71_FLASH_SIZE);
    memory_region_add_subregion(sysmem, 0, alias);

    memory_region_init_ram(sram, NULL, "samv71.sram", SAMV71_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, SAMV71_SRAM_BASE, sram);

    memory_region_init_io(regs, NULL, &sam_regs_ops, NULL, "samv71.regs", SAMV71_REGS_SIZE);
    memory_region_add_subregion_overlap(sysmem, SAMV71_REGS_BASE, regs, -1000);
    memory_region_init_io(eefc, NULL, &sam_eefc_ops, NULL, "samv71.eefc", 0x200);
    memory_region_add_subregion(sysmem, SAMV71_EEFC, eefc);

    cpuclk = clock_new(OBJECT(ms), "CPUCLK");
    clock_set_hz(cpuclk, SAMV71_CPU_HZ);
    refclk = clock_new(OBJECT(ms), "REFCLK");
    clock_set_hz(refclk, SAMV71_CPU_HZ / 8);

    armv7m = qdev_new(TYPE_ARMV7M);
    object_property_add_child(OBJECT(ms), "armv7m", OBJECT(armv7m));
    qdev_prop_set_uint32(armv7m, "num-irq", SAMV71_NUM_IRQ);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 3);
    qdev_prop_set_uint32(armv7m, "mpu-ns-regions", 16);    /* the SAMV71's M7 has 16; QEMU's default is 8 */
    qdev_prop_set_string(armv7m, "cpu-type", ms->cpu_type);
    qdev_connect_clock_in(armv7m, "cpuclk", cpuclk);
    qdev_connect_clock_in(armv7m, "refclk", refclk);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(sysmem), &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(armv7m), &error_fatal);
    sam_tc_init(sysmem, armv7m);
    sam_aes_init(sysmem, armv7m);
    sam_periph_init(sysmem, armv7m);

    armv7m_load_kernel(ARM_CPU(first_cpu), NULL, 0, 0);
}

static void samv71_lite_machine_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m7"),
        NULL
    };

    mc->desc = "Microchip ATSAMV71, minimal (boots the RCD 330 MCU firmware; vw-rcd330-desay-b-version-qemu)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m7");
    mc->valid_cpu_types = valid_cpu_types;
    mc->init = samv71_lite_init;
    mc->max_cpus = 1;
}

DEFINE_MACHINE_ARM("samv71-lite", samv71_lite_machine_init)
