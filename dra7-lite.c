/*
 * dra7-lite: a minimal TI DRA722 machine for QEMU, made to boot the RCD 330's own 3.14 kernel.
 *
 * Only what the kernel needs to start is modelled for real: one Cortex-A15 with its generic timer,
 * the GIC at the DRA7 address, 1 GB of RAM at 0x80000000 and UART3 (the radio's console, ttyS2).
 *
 * Everything else in the chip's peripheral space (0x40000000-0x7fffffff) is a "register file":
 * reads return the last value written, so the TI start-up code sees the clocks, power domains and
 * modules it switched on. Values the kernel waits for are forced from a text file (DRA7_REGS), so
 * most fixes need no QEMU rebuild. Every address the kernel touches is logged once (DRA7_LOG), and a
 * register read over and over (a polling loop) is reported with the code address doing it.
 *
 * Override file, one rule per line:   ADDRESS [MASK] VALUE   # comment
 * On a read, the bits in MASK (default all) come from VALUE, the rest from the last write.
 *                                     ADDRESS clkctrl        # comment
 * marks a clock-control register: its IDLEST field follows its MODULEMODE field, as on the chip.
 *                                     ADDRESS dpll           # comment
 * marks a DPLL status register: locked or bypassed according to the CLKMODE register before it.
 *
 * This file is part of vw-rcd330-desay-b-version-qemu. GPL-2.0-or-later, like QEMU.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/cpu/a15mpcore.h"
#include "hw/char/serial-mm.h"
#include "hw/usb/hcd-dwc3.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "system/physmem.h"
#include "ui/console.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"

#define DRA7_RAM_BASE   0x80000000ULL
#define DRA7_REGS_BASE  0x40000000ULL
#define DRA7_REGS_SIZE  0x40000000ULL
#define DRA7_MPU_PRIV   0x48210000ULL   /* GIC distributor +0x1000, CPU interface +0x2000 */
#define DRA7_UART3      0x48020000ULL
#define DRA7_GIC_SPIS   192             /* "arm,routable-irqs" in the radio's device tree */
#define DRA7_POLL_REPORT 2000           /* same register read this many times in a row */

/*
 * IRQ crossbar (radio DT: ti,irq-crossbar at 0x4a002a48). Peripheral interrupt sources are not wired to
 * the GIC directly: the kernel picks a free GIC line for each source and writes the source number into
 * that line's 16-bit register. Lines listed in ti,irqs-reserved have no register, so register n belongs
 * to the n-th non-reserved line. The source numbers are the ones the device tree gives each device.
 */
#define DRA7_XBAR_BASE    0x4a002a48ULL
#define DRA7_XBAR_LINES   160           /* ti,max-irqs */
#define DRA7_XBAR_SOURCES 400           /* ti,max-crossbar-sources */
#define DRA7_SRC_UART3    0x45          /* serial@48020000 */
#define DRA7_SRC_USB1     0x47          /* usb@48890000 "host" */
#define DRA7_USB1         0x48890000ULL /* DWC3 core of USB1; xHCI at +0, globals at +0xc100 */

static FILE *dra7_log;

static const uint8_t dra7_xbar_reserved[] = { 0, 1, 2, 3, 5, 6, 131, 132 };

typedef struct {
    qemu_irq gic[DRA7_XBAR_LINES];
    qemu_irq *in;
    uint16_t src[DRA7_XBAR_LINES];      /* source routed to each GIC line */
    int16_t reg_line[DRA7_XBAR_LINES];  /* register index -> GIC line */
    int nregs;
    bool level[DRA7_XBAR_SOURCES];
} Dra7Xbar;

static Dra7Xbar dra7_xbar;

static void dra7_xbar_set(void *opaque, int src, int level)
{
    dra7_xbar.level[src] = level;
    for (int l = 0; l < DRA7_XBAR_LINES; l++) {
        if (dra7_xbar.src[l] == src) {
            qemu_set_irq(dra7_xbar.gic[l], level);
        }
    }
}

static uint64_t dra7_xbar_read(void *opaque, hwaddr off, unsigned size)
{
    int i = off / 2;
    return i < dra7_xbar.nregs ? dra7_xbar.src[dra7_xbar.reg_line[i]] : 0;
}

static void dra7_xbar_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    int i = off / 2, line;
    if (i >= dra7_xbar.nregs || data >= DRA7_XBAR_SOURCES) {
        return;
    }
    line = dra7_xbar.reg_line[i];
    if (data && dra7_xbar.src[line] != data) {
        fprintf(dra7_log, "XBAR GIC SPI %d <- source %d\n", line, (int)data);
    }
    dra7_xbar.src[line] = data;
    qemu_set_irq(dra7_xbar.gic[line], dra7_xbar.level[data]);
}

static const MemoryRegionOps dra7_xbar_ops = {
    .read = dra7_xbar_read,
    .write = dra7_xbar_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 2, .max_access_size = 2 },
    .valid = { .min_access_size = 2, .max_access_size = 4 },
};

static void dra7_xbar_init(MemoryRegion *sysmem, DeviceState *gic)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    int n = 0;

    for (int l = 0; l < DRA7_XBAR_LINES; l++) {
        bool reserved = false;
        for (size_t k = 0; k < sizeof(dra7_xbar_reserved); k++) {
            reserved |= dra7_xbar_reserved[k] == l;
        }
        dra7_xbar.gic[l] = qdev_get_gpio_in(gic, l);
        dra7_xbar.src[l] = 0;
        if (!reserved) {
            dra7_xbar.reg_line[n++] = l;
        }
    }
    dra7_xbar.nregs = n;
    dra7_xbar.in = qemu_allocate_irqs(dra7_xbar_set, NULL, DRA7_XBAR_SOURCES);
    memory_region_init_io(mr, NULL, &dra7_xbar_ops, NULL, "dra7.irq-crossbar", n * 2);
    memory_region_add_subregion(sysmem, DRA7_XBAR_BASE, mr);
}

typedef struct {
    uint32_t val;       /* last value written */
    uint32_t mask;      /* bits forced on read */
    uint32_t force;
    uint32_t touched;   /* 1 = read logged, 2 = write logged */
    bool clkctrl;       /* a CM_*_CLKCTRL register: IDLEST follows MODULEMODE */
    bool dpll;          /* a CM_IDLEST_DPLL_* register: status follows CM_CLKMODE_DPLL_* (4 bytes before) */
} Dra7Reg;

static GHashTable *dra7_regs;
static FILE *dra7_log;
static hwaddr dra7_last_read = -1;
static uint64_t dra7_repeat;

static Dra7Reg *dra7_reg(hwaddr word)
{
    Dra7Reg *r = g_hash_table_lookup(dra7_regs, (gpointer)(uintptr_t)word);
    if (!r) {
        r = g_new0(Dra7Reg, 1);
        g_hash_table_insert(dra7_regs, (gpointer)(uintptr_t)word, r);
    }
    return r;
}

static void dra7_where(uint32_t *pc, uint32_t *lr)
{
    *pc = *lr = 0;
    if (current_cpu) {
        CPUARMState *env = cpu_env(current_cpu);
        *pc = env->regs[15];    /* start of the translated block: approximate */
        *lr = env->regs[14];
    }
}

static uint64_t dra7_regs_read(void *opaque, hwaddr off, unsigned size)
{
    hwaddr addr = DRA7_REGS_BASE + off, word = addr & ~3ULL;
    Dra7Reg *r = dra7_reg(word);
    uint32_t v = (r->val & ~r->mask) | (r->force & r->mask), pc, lr;

    if (r->clkctrl) {
        /* IDLEST (bits 17:16) is 0 "functional" while MODULEMODE (bits 1:0) is on, 3 "disabled" when off. */
        v = (v & ~0x30000u) | ((v & 3) ? 0 : 0x30000u);
    }
    if (r->dpll) {
        /* CLKMODE EN 7 = locked (ST_DPLL_CLK, bit 0); 4-6 = bypass (ST_MN_BYPASS, bit 8). */
        uint32_t en = dra7_reg(word - 4)->val & 7;
        v = en == 7 ? 1 : (en >= 4 ? 0x100 : 0);
    }

    if (!(r->touched & 1)) {
        r->touched |= 1;
        dra7_where(&pc, &lr);
        fprintf(dra7_log, "R %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, v, pc, lr);
    }
    if (word == dra7_last_read) {
        if (++dra7_repeat == DRA7_POLL_REPORT) {
            dra7_where(&pc, &lr);
            fprintf(dra7_log, "POLL %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, v, pc, lr);
            fflush(dra7_log);
        }
    } else {
        dra7_last_read = word;
        dra7_repeat = 0;
    }
    return extract32(v, (addr & 3) * 8, size * 8);
}

static void dra7_regs_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    hwaddr addr = DRA7_REGS_BASE + off, word = addr & ~3ULL;
    Dra7Reg *r = dra7_reg(word);
    uint32_t pc, lr;

    r->val = deposit32(r->val, (addr & 3) * 8, size * 8, data);
    if (!(r->touched & 2)) {
        r->touched |= 2;
        dra7_where(&pc, &lr);
        fprintf(dra7_log, "W %08" PRIx64 " = %08x  pc~%08x lr=%08x\n", word, r->val, pc, lr);
    }
    dra7_last_read = -1;
}

static const MemoryRegionOps dra7_regs_ops = {
    .read = dra7_regs_read,
    .write = dra7_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void dra7_load_overrides(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;

    if (!f) {
        error_report("dra7-lite: cannot open DRA7_REGS file %s", path);
        exit(1);
    }
    while (fgets(line, sizeof(line), f)) {
        unsigned long long a, b, c;
        char *hash = strchr(line, '#');
        if (hash) {
            *hash = 0;
        }
        if (sscanf(line, "%llx", &a) == 1 && (strstr(line, "clkctrl") || strstr(line, "dpll"))) {
            dra7_reg(a & ~3ULL)->clkctrl = strstr(line, "clkctrl") != NULL;
            dra7_reg(a & ~3ULL)->dpll = strstr(line, "dpll") != NULL;
            n++;
            continue;
        }
        int k = sscanf(line, "%llx %llx %llx", &a, &b, &c);
        if (k < 2) {
            continue;
        }
        Dra7Reg *r = dra7_reg(a & ~3ULL);
        if (k == 2) {
            r->mask = 0xffffffff;
            r->force = b;
        } else {
            r->mask = b;
            r->force = c;
        }
        n++;
    }
    fclose(f);
    fprintf(dra7_log, "# %d register rules from %s\n", n, path);
}

/*
 * Emulator-only display (not on the radio): a guest framebuffer in RAM that QEMU shows, e.g. over VNC.
 * The guest driver (emufb/ in vw-rcd330-desay-b-version-qemu) reads the size, allocates the buffer and writes its physical
 * address. Registers at DRA7_EMUFB (an address unused by the radio's device tree), 32-bit:
 *   0x00 ID "EMFB" (0x424d4645)   0x04 width   0x08 height   0x0c buffer address   0x10 enable
 * Pixels are XRGB8888, one row after another with no padding.
 */
#define DRA7_EMUFB     0x4fff0000ULL
#define DRA7_EMUFB_ID  0x424d4645
#define DRA7_EMUFB_W   800              /* the radio's LCD */
#define DRA7_EMUFB_H   480

typedef struct {
    QemuConsole *con;
    uint32_t addr, enable;
    bool changed;
} Dra7Fb;

static Dra7Fb dra7_fb;

static void dra7_fb_unmap(pixman_image_t *image, void *unused)
{
    physical_memory_unmap(pixman_image_get_data(image),
                          pixman_image_get_stride(image) * pixman_image_get_height(image), 0, 0);
}

static bool dra7_fb_update(void *opaque)
{
    if (dra7_fb.changed) {
        DisplaySurface *ds = NULL;
        dra7_fb.changed = false;
        if (dra7_fb.enable && dra7_fb.addr) {
            hwaddr len = DRA7_EMUFB_W * DRA7_EMUFB_H * 4, mapped = len;
            void *data = physical_memory_map(dra7_fb.addr, &mapped, false);
            if (data && mapped == len) {
                ds = qemu_create_displaysurface_from(DRA7_EMUFB_W, DRA7_EMUFB_H, PIXMAN_x8r8g8b8,
                                                     DRA7_EMUFB_W * 4, data);
                pixman_image_set_destroy_function(ds->image, dra7_fb_unmap, NULL);
            } else if (data) {
                physical_memory_unmap(data, mapped, 0, 0);
            }
        }
        if (ds) {
            qemu_console_set_surface(dra7_fb.con, ds);
        }
    }
    if (dra7_fb.enable) {
        qemu_console_update_full(dra7_fb.con);
    }
    return true;
}

static const GraphicHwOps dra7_fb_ops = {
    .gfx_update = dra7_fb_update,
};

static uint64_t dra7_fb_read(void *opaque, hwaddr off, unsigned size)
{
    switch (off) {
    case 0x00: return DRA7_EMUFB_ID;
    case 0x04: return DRA7_EMUFB_W;
    case 0x08: return DRA7_EMUFB_H;
    case 0x0c: return dra7_fb.addr;
    case 0x10: return dra7_fb.enable;
    }
    return 0;
}

static void dra7_fb_write(void *opaque, hwaddr off, uint64_t data, unsigned size)
{
    if (off == 0x0c) {
        dra7_fb.addr = data;
    } else if (off == 0x10) {
        dra7_fb.enable = data & 1;
    } else {
        return;
    }
    dra7_fb.changed = true;
}

static const MemoryRegionOps dra7_fb_mmio_ops = {
    .read = dra7_fb_read,
    .write = dra7_fb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dra7_fb_init(MemoryRegion *sysmem)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &dra7_fb_mmio_ops, NULL, "dra7.emufb", 0x100);
    memory_region_add_subregion(sysmem, DRA7_EMUFB, mr);
    dra7_fb.con = qemu_graphic_console_create(NULL, 0, &dra7_fb_ops, NULL);
}

static struct arm_boot_info dra7_binfo = {
    .loader_start = DRA7_RAM_BASE,
    .board_id = -1,
};

static void dra7_lite_init(MachineState *ms)
{
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *regs = g_new(MemoryRegion, 1);
    const char *log = getenv("DRA7_LOG"), *rules = getenv("DRA7_REGS");
    DeviceState *gic;
    Object *cpuobj;

    if (ms->ram_size > 1 * GiB) {
        error_report("dra7-lite: at most 1 GB of RAM (0x80000000-0xbfffffff)");
        exit(1);
    }
    dra7_log = log ? fopen(log, "w") : stderr;
    if (!dra7_log) {
        error_report("dra7-lite: cannot write DRA7_LOG file %s", log);
        exit(1);
    }
    setvbuf(dra7_log, NULL, _IOLBF, 0);
    dra7_regs = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    if (rules) {
        dra7_load_overrides(rules);
    }

    cpuobj = object_new(ms->cpu_type);
    /* No secure monitor: TI's secure-ROM calls (SMC) are answered by QEMU and return "not supported". */
    object_property_set_bool(cpuobj, "has_el3", false, &error_abort);
    if (object_property_find(cpuobj, "has_el2")) {
        object_property_set_bool(cpuobj, "has_el2", false, &error_abort);
    }
    object_property_set_int(cpuobj, "reset-cbar", DRA7_MPU_PRIV, &error_abort);
    /* The radio's kernel programs the counter to 6.144 MHz (20 MHz system clock); tick at that rate. */
    object_property_set_int(cpuobj, "cntfrq", 6144000, &error_abort);
    qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);

    gic = qdev_new(TYPE_A15MPCORE_PRIV);
    qdev_prop_set_uint32(gic, "num-cpu", 1);
    qdev_prop_set_uint32(gic, "num-irq", DRA7_GIC_SPIS + GIC_INTERNAL);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gic), 0, DRA7_MPU_PRIV);
    sysbus_connect_irq(SYS_BUS_DEVICE(gic), 0, qdev_get_gpio_in(DEVICE(cpuobj), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(gic), 1, qdev_get_gpio_in(DEVICE(cpuobj), ARM_CPU_FIQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(gic), 2, qdev_get_gpio_in(DEVICE(cpuobj), ARM_CPU_VIRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(gic), 3, qdev_get_gpio_in(DEVICE(cpuobj), ARM_CPU_VFIQ));

    memory_region_add_subregion(sysmem, DRA7_RAM_BASE, ms->ram);
    memory_region_init_io(regs, NULL, &dra7_regs_ops, NULL, "dra7.regs", DRA7_REGS_SIZE);
    memory_region_add_subregion_overlap(sysmem, DRA7_REGS_BASE, regs, -1000);

    dra7_xbar_init(sysmem, gic);
    dra7_fb_init(sysmem);

    /* UART3, the radio's console (ttyS2). */
    serial_mm_init(sysmem, DRA7_UART3, 2, dra7_xbar.in[DRA7_SRC_UART3], 115200, serial_hd(0),
                   DEVICE_LITTLE_ENDIAN);

    /*
     * USB1: QEMU's DWC3 model (xHCI plus DWC3 global registers) where the radio's USB1 core is. The TI
     * wrapper (0x48880000) and the PHYs stay in the register file. Mac USB devices are attached with
     * -device usb-host,bus=usb1.0,...
     */
    {
        USBDWC3 *usb = USB_DWC3(qdev_new(TYPE_USB_DWC3));
        object_property_set_link(OBJECT(&usb->sysbus_xhci), "dma", OBJECT(sysmem), &error_abort);
        qdev_prop_set_uint32(DEVICE(usb), "intrs", 1);
        qdev_prop_set_uint32(DEVICE(usb), "slots", 32);   /* the model defaults to one device */
        /* USB 2 ports for keyboard, tablet, network, disk and Mac devices; set on the xHCI inside the DWC3 */
        qdev_prop_set_uint32(DEVICE(&usb->sysbus_xhci.xhci), "p2", 8);
        qdev_prop_set_uint32(DEVICE(&usb->sysbus_xhci.xhci), "p3", 8);
        object_property_add_child(OBJECT(ms), "usb1", OBJECT(usb));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(usb), 0, DRA7_USB1);
        sysbus_connect_irq(SYS_BUS_DEVICE(&usb->sysbus_xhci), 0, dra7_xbar.in[DRA7_SRC_USB1]);
    }

    dra7_binfo.ram_size = ms->ram_size;
    dra7_binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    arm_load_kernel(ARM_CPU(cpuobj), ms, &dra7_binfo);
}

static void dra7_lite_machine_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a15"),
        NULL
    };

    mc->desc = "TI DRA722, minimal (boots the RCD 330 kernel; vw-rcd330-desay-b-version-qemu)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "dra7.ram";
    mc->init = dra7_lite_init;
    mc->max_cpus = 1;
    mc->ignore_memory_transaction_failures = true;
}

DEFINE_MACHINE_ARM("dra7-lite", dra7_lite_machine_init)
