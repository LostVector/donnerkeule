// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <errno.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef long long atomic64_t;
typedef void (*tbv_path_tx_done_fn)(void *, int);
typedef void (*tbv_path_tx_done_batch_fn)(void *, u32, int);

#define TBV_TX_DONE_BATCH_GROUPS 16u
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_first_entry(h, t, m) container_of((h)->next, t, m)
struct list_head { struct list_head *next, *prev; };
static void init(struct list_head *p) { p->next = p; p->prev = p; }
#define LIST_HEAD(h) struct list_head h = { &h, &h }
static bool list_empty(const struct list_head *p) { return p->next == p; }
static void list_add_tail(struct list_head *p, struct list_head *h)
{
        assert(p->next == p && p->prev == p);
        p->prev = h->prev;
        p->next = h;
        h->prev->next = p;
        h->prev = p;
}
static void list_del_init(struct list_head *p)
{
        p->prev->next = p->next;
        p->next->prev = p->prev;
        init(p);
}

static void take_lock(bool *lock) { assert(!*lock); *lock = true; }
#define spin_lock_irqsave(lock, flags) do { (flags) = 0; take_lock(lock); } while (0)
static void drop_lock(bool *lock) { assert(*lock); *lock = false; }
#define spin_unlock_irqrestore(lock, flags) do { (void)(flags); drop_lock(lock); } while (0)
#define atomic64_inc(p) (++*(p))
#define atomic64_add(n, p) (*(p) += (n))
static void atomic_sub(u32 amount, u32 *value) { assert(*value >= amount); *value -= amount; }

struct tbv_tx_done_entry {
        tbv_path_tx_done_batch_fn batch_fn;
        tbv_path_tx_done_fn single_fn;
        void *ctx;
        u32 count;
};
struct tbv_tx_complete_batch { struct list_head frames; u32 count; bool canceled; };
struct tbv_state { atomic64_t data_tx_completed, data_tx_canceled; };
struct tbv_path {
        struct tbv_state *state;
        struct list_head tx_free;
        bool tx_lock, wake;
        u32 tx_free_count, tx_inflight, builds, schedules;
        int build_work;
        atomic64_t control_tx_completed, control_tx_queue_max_ms, data_tx_completed;
};
struct tbv_tx_packet {
        struct list_head node;
        bool control, finished;
        unsigned long queued_jiffies;
        int *status;
};
struct ring_frame { struct list_head list; unsigned size, flags, sof, eof; void *callback; };
struct tbv_data_frame {
        struct list_head node;
        struct ring_frame frame;
        struct tbv_tx_packet *packet;
        tbv_path_tx_done_batch_fn done_batch;
        tbv_path_tx_done_fn done;
        void *done_ctx, *owner_ctx;
        u32 len, start_credit_group_frames;
        bool queued, inflight;
};
static unsigned long jiffies = 100;
static struct tbv_state *tbv_path_state(struct tbv_path *p) { return p->state; }
static bool tbv_path_maybe_wake_build_locked(struct tbv_path *p)
{
        assert(p->tx_lock);
        return p->wake;
}
static void tbv_path_queue_delayed_work(struct tbv_path *p, int *work, unsigned long delay)
{
        assert(!p->tx_lock && work == &p->build_work && delay == 0);
        p->builds++;
}
static void tbv_path_schedule_tx(struct tbv_path *p)
{
        assert(!p->tx_lock && !p->tx_inflight);
        p->schedules++;
}
static u64 jiffies_to_msecs(unsigned long value) { return value; }
static void tbv_path_atomic64_max_ms(atomic64_t *p, u64 value)
{
        if (value > (u64)*p)
                *p = value;
}
static void tbv_path_finish_raw_stream_if_needed(struct tbv_path *p, struct tbv_tx_packet *packet)
{
        assert(!p->tx_lock);
        packet->finished = true;
}
static void tbv_path_tx_packet_release(struct tbv_tx_packet *p, int status)
{
        assert(p->finished && *p->status == 1);
        *p->status = status;
}
#include "helpers.c"

struct callback {
        u32 frames, calls;
        int status;
};
static void complete(void *context, u32 frames, int status)
{
        struct callback *c = context;
        c->frames += frames;
        c->calls++;
        c->status = status;
}
static void complete_one(void *context, int status) { complete(context, 1, status); }

static void init_frame(struct tbv_data_frame *frame, struct list_head *batch)
{
        *frame = (struct tbv_data_frame) {
                .frame = { .size = 37, .flags = 12, .sof = 1, .eof = 1, .callback = frame },
                .owner_ctx = frame, .len = 37, .inflight = true, .queued = true,
        };
        init(&frame->node);
        init(&frame->frame.list);
        list_add_tail(&frame->frame.list, batch);
}

int main(void)
{
        struct tbv_tx_done_entry entries[TBV_TX_DONE_BATCH_GROUPS];
        u32 used = 0;

        assert(tbv_tx_done_batch_add(entries, &used, complete, NULL, NULL));
        assert(!used);

        for (unsigned canceled = 0; canceled < 2; canceled++)
        for (unsigned has_state = 0; has_state < 2; has_state++)
        for (unsigned wake = 0; wake < 2; wake++) {
                struct tbv_path path = { .wake = wake };
                struct tbv_state state = {};
                struct tbv_tx_complete_batch batch = { .canceled = canceled };
                struct tbv_data_frame frames[40];
                struct callback callbacks[40] = {};
                int packet_status[3] = { 1, 1, 1 };
                struct tbv_tx_packet packets[3] = {
                        { .control = true, .queued_jiffies = 70, .status = &packet_status[0] },
                        { .control = true, .status = &packet_status[1] },
                        { .status = &packet_status[2] },
                };
                int expected = canceled ? -ECANCELED : 0;
                path.state = has_state ? &state : NULL;
                init(&path.tx_free);
                init(&batch.frames);
                tbv_path_tx_complete_flush(&path, &batch);
                assert(!path.schedules);
                for (unsigned i = 0; i < 40; i++) {
                        init_frame(&frames[i], &batch.frames);
                        if (i < 3) {
                                init(&packets[i].node);
                                frames[i].packet = &packets[i];
                        } else if (i < 6) {
                                frames[i].done_batch = complete;
                                frames[i].done_ctx = &callbacks[3];
                        } else if (i > 6 && i < 25) {
                                frames[i].done_batch = complete;
                                frames[i].done_ctx = &callbacks[i];
                        } else if (i < 39) {
                                frames[i].done = complete_one;
                                frames[i].done_ctx = &callbacks[i];
                        }
                }
                batch.count = path.tx_inflight = 40;
                tbv_path_tx_complete_flush(&path, &batch);
                assert(!batch.count && list_empty(&batch.frames));
                assert(!path.tx_inflight && path.tx_free_count == 40);
                assert(path.builds == wake && path.schedules == 1);
                assert(state.data_tx_completed == (has_state && !canceled ? 40 : 0));
                assert(state.data_tx_canceled == (has_state && canceled ? 40 : 0));
                assert(path.control_tx_completed == (canceled ? 0 : 2));
                assert(path.control_tx_queue_max_ms == (canceled ? 0 : 30));
                assert(path.data_tx_completed == (canceled ? 0 : 38));
                assert(callbacks[3].frames == 3 && callbacks[3].calls == 1);
                assert(callbacks[3].status == expected);
                for (unsigned i = 0; i < 3; i++)
                        assert(packet_status[i] == expected);
                for (unsigned i = 6; i < 39; i++) {
                        assert(callbacks[i].calls == 1 && callbacks[i].frames == 1);
                        assert(callbacks[i].status == expected);
                }
                for (unsigned i = 0; i < 40; i++) {
                        assert(!frames[i].packet && !frames[i].done && !frames[i].done_batch);
                        assert(!frames[i].done_ctx && !frames[i].owner_ctx && !frames[i].len);
                        assert(!frames[i].queued && !frames[i].inflight && !frames[i].frame.callback);
                        assert(!frames[i].frame.size && !frames[i].frame.sof && !frames[i].frame.eof);
                        assert(!frames[i].frame.flags);
                }
        }
        puts("PASS TX batch: grouped completion, capacity spill, canceled frames and cleared ownership");
        return 0;
}
