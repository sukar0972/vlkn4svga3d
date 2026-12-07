/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_VLKN_SVGA_H
#define QEMU_VLKN_SVGA_H
/* Keep VMware's protocol names out of vmware_vga.c's legacy enum namespace. */
typedef struct VlknSvga VlknSvga;
/* Called when the guest defines the primary screen object: switch the
 * console to a packed 32-bit width x height scanout of VRAM offset 0. */
typedef void VlknSvgaSetMode(void *opaque, uint32_t width, uint32_t height);
VlknSvga *vlkn_svga_new(PCIDevice *pci, QemuConsole *console,
                       MemoryRegion *vram, VlknSvgaSetMode *set_mode,
                       void *mode_opaque, Error **errp);
void vlkn_svga_free(VlknSvga *renderer);
/* End of a FIFO batch: submit queued GPU work and clear FIFO_BUSY. */
void vlkn_svga_submit(VlknSvga *renderer, uint8_t *fifo, uint32_t min);
void vlkn_svga_reset(VlknSvga *renderer);
/* Asynchronous fences: FENCE no longer waits for the GPU. Completion writes
 * SVGA_FIFO_FENCE from the main loop and raises SVGA_IRQFLAG_ANY_FENCE, so
 * the device must expose an interrupt pin and the IRQ status port. */
void vlkn_svga_set_async_fences(VlknSvga *renderer, bool enabled);
uint32_t vlkn_svga_irq_status(VlknSvga *renderer);
void vlkn_svga_irq_ack(VlknSvga *renderer, uint32_t flags);
/* Returns true when the write queued work for the FIFO worker. */
bool vlkn_svga_reg_write(VlknSvga *renderer, uint32_t reg, uint32_t value, bool threaded);
bool vlkn_svga_command_buffers_pending(VlknSvga *renderer);
/* Process one submission and return whether the worker should run again. */
bool vlkn_svga_process_command_buffer(VlknSvga *renderer);
/* Report presents whose GPU copy into VRAM has finished to the display, without
 * blocking; call on display refresh. */
void vlkn_svga_deliver_presents(VlknSvga *renderer);
/* True while a guest-backed screen target is shown from a host buffer; the
 * device must not scan out VRAM then. */
bool vlkn_svga_owns_display(VlknSvga *renderer);
/* Wait for GPU presents into VRAM still in flight; call before the CPU writes
 * the scanout. */
void vlkn_svga_finish_presents(VlknSvga *renderer);
/* Advertise guest-backed objects (MOBs, GB surfaces, screen targets). */
void vlkn_svga_set_guest_backed(VlknSvga *renderer, bool enabled);
void vlkn_svga_fifo_init(VlknSvga *renderer, uint32_t *fifo);
uint32_t vlkn_svga_reg(VlknSvga *renderer, uint32_t reg);
/* Returns consumed bytes, 0 for legacy commands, -1 for incomplete/error. */
int vlkn_svga_dispatch(VlknSvga *renderer, uint8_t *fifo, uint32_t min,
                       uint32_t max, uint32_t next, uint32_t stop);
#endif
