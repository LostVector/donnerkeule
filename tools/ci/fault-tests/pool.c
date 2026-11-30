// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t dma_addr_t;
typedef void (*tbv_path_tx_done_fn)(void *, int);
#define DMA_TO_DEVICE 0
static void take_lock(pthread_mutex_t *p) { assert(!pthread_mutex_lock(p)); }
#define spin_lock_irqsave(p, f) do { (f) = 0; take_lock(p); } while (0)
static void drop_lock(pthread_mutex_t *p) { assert(!pthread_mutex_unlock(p)); }
#define spin_unlock_irqrestore(p, f) do { (void)(f); drop_lock(p); } while (0)
#define pr_warn_ratelimited(...) ((void)0)
struct list_head { struct list_head *next, *prev; };
static void init(struct list_head *p) { p->next = p; p->prev = p; }
static void list_add_tail(struct list_head *p, struct list_head *h)
{
        assert(p->next == p && p->prev == p);
        p->prev = h->prev;
        p->next = h;
        h->prev->next = p;
        h->prev = p;
}
struct tb_ring { int unused; };
struct device { bool ready; };
struct tbv_ring_ops { struct device *(*dma_device)(struct tb_ring *); };
struct tbv_path {
        pthread_mutex_t tx_lock;
        struct list_head tx_control_free;
        struct tb_ring *tx_ring;
        const struct tbv_ring_ops *ring_ops;
};
struct tbv_tx_packet {
        struct list_head node;
        struct tbv_path *path;
        u8 *buf;
        u32 len, start_credit_group_frames;
        dma_addr_t dma;
        tbv_path_tx_done_fn done;
        void *done_ctx, *owner_ctx;
        unsigned long queued_jiffies;
        bool control, pooled, queued, inflight, zcopy, unmap_dma;
        u8 control_buf[64];
};
static struct device device;
static unsigned unmaps, frees;
static struct device *test_dma_device(struct tb_ring *r) { return &device; }
static const struct tbv_ring_ops ops = { .dma_device = test_dma_device };
static bool tbv_dma_device_ready(struct device *d) { return d->ready; }
static void dma_unmap_page(struct device *d, dma_addr_t a, u32 n, int dir)
{
        assert(d == &device && a == 8 && n == 37 && dir == DMA_TO_DEVICE);
        unmaps++;
}
static void kfree(void *p) { assert(p); frees++; }
#include "helpers.c"
static unsigned callbacks;
static int want_status;
static void callback(void *ctx, int status)
{
        struct tbv_tx_packet *packet = ctx;
        assert(status == want_status && packet->len == 37 && packet->owner_ctx == ctx);
        assert(packet->path->tx_control_free.next == &packet->path->tx_control_free);
        callbacks++;
}

int main(void)
{
        for (unsigned pooled = 0; pooled < 2; pooled++)
        for (unsigned control = 0; control < 2; control++)
        for (unsigned zcopy = 0; zcopy < 2; zcopy++)
        for (unsigned unmap = 0; unmap < 2; unmap++)
        for (unsigned ready = 0; ready < 2; ready++)
        for (unsigned done = 0; done < 2; done++)
        for (unsigned failed = 0; failed < 2; failed++) {
                struct tbv_path path = { .ring_ops = &ops };
                struct tbv_tx_packet packet = {
                        .path = &path, .len = 37, .dma = 8, .pooled = pooled,
                        .control = control, .zcopy = zcopy, .unmap_dma = unmap,
                        .inflight = true, .queued = true,
                };
                bool returned = pooled && control && !zcopy;
                assert(!pthread_mutex_init(&path.tx_lock, NULL));
                init(&path.tx_control_free);
                init(&packet.node);
                packet.buf = packet.control_buf;
                packet.owner_ctx = &packet;
                packet.done_ctx = &packet;
                packet.done = done ? callback : NULL;
                device.ready = ready;
                want_status = failed ? -ECANCELED : 0;
                callbacks = unmaps = frees = 0;
                tbv_path_tx_packet_release(&packet, want_status);
                assert(callbacks == done && unmaps == (zcopy && unmap && ready));
                assert(!packet.done && !packet.done_ctx && !packet.owner_ctx);
                assert(!packet.len && !packet.inflight && !packet.queued);
                assert((path.tx_control_free.next == &packet.node) == returned);
                assert(frees == (zcopy ? 1 : (!control ? 2 : !pooled)));
                assert(!pthread_mutex_destroy(&path.tx_lock));
        }
        puts("PASS TX packet release: 128 cases, callback before reuse, DMA unmap and ownership");
        return 0;
}
