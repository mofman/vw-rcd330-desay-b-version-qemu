/*
 * emufb: framebuffer for the dra7-lite emulator only. Never part of the radio payload.
 *
 * Talks to the emulator display at 0x4fff0000 (see dra7-lite.c): reads the screen size, allocates the
 * buffer in RAM, tells the emulator where it is and registers /dev/fb0 (XRGB8888). With the radio
 * kernel's built-in framebuffer console, the kernel console appears on the emulator screen; Weston's
 * fbdev backend can draw to it.
 *
 * Built against the radio-compatible 3.14 tree (build-emufb.sh in vw-rcd330-desay-b-version-qemu). GPL-2.0.
 */
#include <linux/fb.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/module.h>

#define EMUFB_BASE 0x4fff0000
#define EMUFB_ID   0x424d4645 /* "EMFB" */

static void __iomem *regs;
static struct fb_info *info;
static void *buf;
static size_t buf_len;
static u32 palette[16];

static int emufb_setcolreg(unsigned regno, unsigned red, unsigned green, unsigned blue,
                           unsigned transp, struct fb_info *fbi)
{
    if (regno >= 16)
        return -EINVAL;
    palette[regno] = ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
    return 0;
}

static struct fb_ops emufb_ops = {
    .owner = THIS_MODULE,
    .fb_read = fb_sys_read,
    .fb_write = fb_sys_write,
    .fb_setcolreg = emufb_setcolreg,
    .fb_fillrect = sys_fillrect,
    .fb_copyarea = sys_copyarea,
    .fb_imageblit = sys_imageblit,
};

static int __init emufb_init(void)
{
    u32 w, h;
    int ret;

    regs = ioremap(EMUFB_BASE, 0x100);
    if (!regs)
        return -ENOMEM;
    if (readl(regs) != EMUFB_ID) {
        pr_info("emufb: no emulator display found\n");
        iounmap(regs);
        return -ENODEV;
    }
    w = readl(regs + 0x04);
    h = readl(regs + 0x08);
    buf_len = PAGE_ALIGN(w * h * 4);
    /* Plain RAM is enough: the emulator has no CPU caches between the guest and the display. */
    buf = alloc_pages_exact(buf_len, GFP_KERNEL | __GFP_ZERO);
    info = framebuffer_alloc(0, NULL);
    if (!buf || !info) {
        ret = -ENOMEM;
        goto fail;
    }
    strlcpy(info->fix.id, "emufb", sizeof(info->fix.id));
    info->fix.smem_start = virt_to_phys(buf);
    info->fix.smem_len = buf_len;
    info->fix.type = FB_TYPE_PACKED_PIXELS;
    info->fix.visual = FB_VISUAL_TRUECOLOR;
    info->fix.line_length = w * 4;
    info->var.xres = info->var.xres_virtual = w;
    info->var.yres = info->var.yres_virtual = h;
    info->var.bits_per_pixel = 32;
    info->var.red.offset = 16;
    info->var.red.length = 8;
    info->var.green.offset = 8;
    info->var.green.length = 8;
    info->var.blue.offset = 0;
    info->var.blue.length = 8;
    info->var.activate = FB_ACTIVATE_NOW;
    info->var.width = info->var.height = -1;
    info->screen_base = (char __iomem *)buf;
    info->screen_size = buf_len;
    info->pseudo_palette = palette;
    info->fbops = &emufb_ops;
    info->flags = FBINFO_DEFAULT | FBINFO_VIRTFB;

    writel(info->fix.smem_start, regs + 0x0c);
    writel(1, regs + 0x10);
    ret = register_framebuffer(info);
    if (ret)
        goto fail;
    pr_info("emufb: %ux%u framebuffer at %08lx\n", w, h, info->fix.smem_start);
    return 0;
fail:
    writel(0, regs + 0x10);
    if (info)
        framebuffer_release(info);
    if (buf)
        free_pages_exact(buf, buf_len);
    iounmap(regs);
    return ret;
}

static void __exit emufb_exit(void)
{
    unregister_framebuffer(info);
    writel(0, regs + 0x10);
    framebuffer_release(info);
    free_pages_exact(buf, buf_len);
    iounmap(regs);
}

module_init(emufb_init);
module_exit(emufb_exit);
MODULE_DESCRIPTION("dra7-lite emulator framebuffer (emulator only)");
MODULE_LICENSE("GPL");
