/*
 * Link the production redo journal against a deterministic memory block device.
 * A successful flush makes all earlier writes durable; between flushes any
 * subset can survive a power cut. Blocks are atomic in this model. No CPU,
 * interrupt, QEMU, real-drive-cache or torn-sector behavior is simulated.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <kernel/journal.h>

enum { DISK_BLOCKS = 100, LOG_START = 5, LOG_BLOCKS = 70,
       BLOCK = JOURNAL_BLOCK_SIZE, SECTORS = BLOCK / VIRTIO_BLK_SECTOR_SIZE,
       MAX_EVENTS = 32 };
typedef unsigned char disk_t[DISK_BLOCKS][BLOCK];
typedef struct {
    int index; /* -1 is a completed flush */
    unsigned char bytes[BLOCK];
} event_t;

static disk_t media, baseline, durable, published;
static event_t events[MAX_EVENTS];
static size_t event_count, write_count, flush_count;
static bool recording;
/* A device error can be reported before or after an operation takes effect.
 * Capture only the operations which really reached the modeled device. */
static size_t fault_at, fault_ops;
static bool fault_after;
static virtio_blk_dev_t device;
static const uint64_t targets[] = {2, 3, 80, 81};
static unsigned cases, old_cases, new_cases, corruptions, fault_attempts, fault_cases;

void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *ptr) { free(ptr); }
int kprintf(const char *fmt, ...) { (void)fmt; return 0; }

static size_t block_index(virtio_blk_dev_t *dev, uint64_t sector, uint32_t count) {
    assert(dev == &device && count == SECTORS && sector % SECTORS == 0);
    assert(sector / SECTORS < DISK_BLOCKS);
    return (size_t)(sector / SECTORS);
}

int64_t virtio_blk_read(virtio_blk_dev_t *dev, uint64_t sector, uint32_t count, void *buf) {
    memcpy(buf, media[block_index(dev, sector, count)], BLOCK);
    return BLOCK;
}

int64_t virtio_blk_write(virtio_blk_dev_t *dev, uint64_t sector, uint32_t count, const void *buf) {
    size_t index = block_index(dev, sector, count);
    bool fail = fault_at && ++fault_ops == fault_at;
    if (fail && !fault_after) return -1;
    memcpy(media[index], buf, BLOCK);
    write_count++;
    if (recording) {
        assert(event_count < MAX_EVENTS);
        events[event_count].index = (int)index;
        memcpy(events[event_count++].bytes, buf, BLOCK);
    }
    return fail ? -1 : BLOCK;
}

int virtio_blk_flush(virtio_blk_dev_t *dev) {
    assert(dev == &device);
    bool fail = fault_at && ++fault_ops == fault_at;
    if (fail && !fault_after) return -1;
    flush_count++;
    if (recording) {
        assert(event_count < MAX_EVENTS);
        events[event_count++].index = -1;
    }
    return fail ? -1 : 0;
}

static journal_sb_t header(const disk_t disk) {
    journal_sb_t result;
    memcpy(&result, disk[LOG_START], sizeof(result));
    return result;
}

static int submit_blocks(journal_t *j, unsigned width, unsigned char fill) {
    journal_tx_t *tx = NULL;
    unsigned char bytes[BLOCK];
    assert(journal_begin(j, &tx) == 0);
    for (unsigned i = 0; i < width; ++i) {
        memset(bytes, fill + i, sizeof(bytes));
        assert(journal_write_block(tx, targets[i], bytes) == 0);
    }
    return journal_commit(j, tx);
}
static void commit_blocks(journal_t *j, unsigned width, unsigned char fill) {
    assert(submit_blocks(j, width, fill) == 0);
}

/* Test against the independently known before/after state, not another
 * execution of the journal. Check all non-journal blocks and a second mount. */
static void check_home(unsigned width, bool after) {
    for (unsigned block = 0; block < DISK_BLOCKS; ++block) {
        if (block >= LOG_START && block < LOG_START + LOG_BLOCKS) continue;
        bool changed = false;
        for (unsigned i = 0; i < width; ++i) {
            if (after && block == targets[i]) {
                unsigned char bytes[BLOCK];
                memset(bytes, 0xa0 + i, sizeof(bytes));
                assert(memcmp(media[block], bytes, BLOCK) == 0);
                changed = true;
            }
        }
        if (!changed) assert(memcmp(media[block], baseline[block], BLOCK) == 0);
    }
}

static void check_cut(unsigned width, const size_t *pending, size_t count, unsigned mask,
                      uint64_t initial_sequence) {
    memcpy(media, durable, sizeof(media));
    for (size_t i = 0; i < count; ++i) {
        if (mask & (1u << i)) {
            const event_t *e = &events[pending[i]];
            memcpy(media[e->index], e->bytes, BLOCK);
        }
    }
    uint64_t sequence = header(media).sequence_num;
    assert(sequence == initial_sequence || sequence == initial_sequence + 1);
    bool after = sequence == initial_sequence + 1;
    journal_t recovered;
    assert(journal_init(&device, LOG_START, LOG_BLOCKS, &recovered) == 0);
    check_home(width, after);
    journal_sb_t h = header(media);
    assert(h.head_block == h.tail_block);
    size_t writes = write_count, flushes = flush_count;
    assert(journal_init(&device, LOG_START, LOG_BLOCKS, &recovered) == 0);
    check_home(width, after);
    assert(write_count == writes && flush_count == flushes);
    cases++;
    if (after) new_cases++; else old_cases++;
}

/* Descriptor and commit CRCs are intact; the duplicate is a structural
 * inconsistency that cannot be detected merely by checking checksums. */
static void check_duplicate_target(void) {
    memcpy(media, published, sizeof(media));
    journal_sb_t sb = header(media);
    assert(sb.head_block != sb.tail_block);
    journal_desc_block_t desc;
    memcpy(&desc, media[LOG_START + sb.head_block], sizeof(desc));
    assert(desc.num_blocks >= 2);
    desc.target_blocks[1] = desc.target_blocks[0];
    desc.checksum = 0;
    desc.checksum = journal_crc32(&desc, sizeof(desc));
    memcpy(media[LOG_START + sb.head_block], &desc, sizeof(desc));
    /* Recovery must not apply ANY home writes before rejecting the descriptor. */
    memcpy(durable, media, sizeof(media));
    size_t writes = write_count, flushes = flush_count;
    journal_t recovered;
    if (journal_init(&device, LOG_START, LOG_BLOCKS, &recovered) == 0) {
        fprintf(stderr, "Accepted checksummed journal with duplicate targets\n");
        exit(1);
    }
    assert(write_count == writes && flush_count == flushes);
    assert(memcmp(media, durable, sizeof(media)) == 0);
    corruptions++;
}

/* Enumerate every possible device failure along the successful operation
 * trace. For writes and flushes, test both failure before an effect and
 * failure after an effect (lost acknowledgement). Every subset of the
 * remaining volatile whole-block writes is eligible to survive the cut. */
static void fault_campaign(unsigned width, size_t operations, uint64_t sequence) {
    for (size_t failure = 1; failure <= operations; ++failure) {
        for (unsigned after = 0; after < 2; ++after) {
            memcpy(media, baseline, sizeof(media));
            journal_t j;
            assert(journal_init(&device, LOG_START, LOG_BLOCKS, &j) == 0);
            event_count = 0;
            fault_at = failure;
            fault_ops = 0;
            fault_after = after != 0;
            recording = true;
            int result = submit_blocks(&j, width, 0xa0);
            recording = false;
            fault_at = 0;
            assert(result != 0);
            assert(fault_ops == failure); /* stop at the failed operation */
            assert(!j.active);
            size_t writes = write_count, flushes = flush_count;
            journal_tx_t *tx = NULL;
            assert(journal_begin(&j, &tx) != 0 && tx == NULL);
            assert(journal_checkpoint(&j) != 0);
            assert(write_count == writes && flush_count == flushes);

            memcpy(durable, baseline, sizeof(durable));
            size_t pending[MAX_EVENTS];
            size_t count = 0;
            for (size_t i = 0; i < event_count; ++i) {
                const event_t *event = &events[i];
                if (event->index >= 0) {
                    pending[count++] = i;
                } else {
                    for (size_t k = 0; k < count; ++k) {
                        const event_t *write = &events[pending[k]];
                        memcpy(durable[write->index], write->bytes, BLOCK);
                    }
                    count = 0;
                }
            }
            assert(count < 8);
            for (unsigned mask = 0; mask < (1u << count); ++mask) {
                check_cut(width, pending, count, mask, sequence);
                fault_cases++;
            }
            fault_attempts++;
        }
    }
}

static void campaign(unsigned width, unsigned warmups) {
    memset(media, 0, sizeof(media));
    assert(journal_format(&device, LOG_START, LOG_BLOCKS) == 0);
    journal_t j;
    assert(journal_init(&device, LOG_START, LOG_BLOCKS, &j) == 0);
    for (unsigned i = 0; i < warmups; ++i) commit_blocks(&j, 1, 0x21);
    memcpy(baseline, media, sizeof(media));
    uint64_t sequence = header(baseline).sequence_num;

    event_count = 0;
    recording = true;
    commit_blocks(&j, width, 0xa0);
    recording = false;
    assert(event_count > 0);
    check_home(width, true);

    memcpy(durable, baseline, sizeof(durable));
    size_t pending[MAX_EVENTS];
    size_t count = 0;
    bool saved_published = false;
    for (size_t prefix = 0;; ++prefix) {
        assert(count < 8); /* bounded exponential enumeration, at most 5 writes */
        for (unsigned mask = 0; mask < (1u << count); ++mask)
            check_cut(width, pending, count, mask, sequence);
        if (prefix == event_count) break;
        const event_t *event = &events[prefix];
        if (event->index >= 0) {
            pending[count++] = prefix;
        } else {
            for (size_t i = 0; i < count; ++i) {
                const event_t *e = &events[pending[i]];
                memcpy(durable[e->index], e->bytes, BLOCK);
            }
            count = 0;
            journal_sb_t sb = header(durable);
            if (!saved_published && sb.head_block != sb.tail_block) {
                memcpy(published, durable, sizeof(published));
                saved_published = true;
            }
        }
    }
    assert(saved_published);
    size_t operations = event_count;
    if (width >= 2) check_duplicate_target();
    fault_campaign(width, operations, sequence);
}

int main(void) {
    device.capacity_sectors = DISK_BLOCKS * SECTORS;
    for (unsigned width = 1; width <= 4; ++width) {
        campaign(width, 0);
        /* 22 single-block commits put the next descriptor at slot 67/69. */
        campaign(width, 22);
    }
    printf("[PASS] Production WAL: %u normal + %u I/O-error persistence cases "
           "(%u old, %u new), %u checksummed duplicate-target rejections; "
           "%u injected I/O errors; second mount idempotent\n",
           cases - fault_cases, fault_cases, old_cases, new_cases,
           corruptions, fault_attempts);
    return 0;
}
