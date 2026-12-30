#include <kernel/virtio_blk.h>
#include <kernel/apic.h>
#include <kernel/event.h>
#include <kernel/trace.h>
#include <kernel/idt.h>
#include <kernel/process.h>
#include <kernel/pmm.h>
#include <kernel/slab.h>
#include <kernel/kernel.h>
#include <kernel/string.h>
#include <kernel/x86_64.h>
#include <shared/errno.h>

static virtio_blk_dev_t g_primary_blk;
static bool             g_primary_blk_registered = false;
static uint64_t         irq_wakes;

static void block_irq(interrupt_frame_t *frame) {
    (void)frame;
    uint64_t flags = event_lock();
    unsigned woke = event_wake_locked(&g_primary_blk, 0, 1, 1, 0);
    if (woke) __atomic_add_fetch(&irq_wakes, woke, __ATOMIC_RELEASE);
    event_unlock(flags);
}

uint64_t virtio_blk_irq_wakes(void) {
    return __atomic_load_n(&irq_wakes, __ATOMIC_ACQUIRE);
}

static int configure_block(virtio_blk_dev_t *dev);
static int reset_locked(virtio_blk_dev_t *dev);

virtio_blk_dev_t *virtio_blk_get_primary(void) {
    return g_primary_blk_registered ? &g_primary_blk : NULL;
}

/* Single-sector/page reads, writes and flushes retain the serialized path.
 * All DMA storage stays live until reset acknowledges device quiescence. */
static virtio_blk_req_hdr_t request_header;
static uint8_t request_status;
static _Alignas(PAGE_SIZE) uint8_t request_data[PAGE_SIZE];

#define READ_BATCH_SLOTS 4U
typedef struct {
    virtio_blk_req_hdr_t header;
    uint8_t status;
    bool seen;
    bool ok;
    uint32_t bytes;
    _Alignas(PAGE_SIZE) uint8_t data[PAGE_SIZE];
} read_slot_t;

static read_slot_t read_slots[READ_BATCH_SLOTS];

static int wait_completion(virtio_blk_dev_t *dev, bool interrupts, uint32_t *length,
                           void **cookie) {
    *cookie = NULL;
    if (interrupts) {
        uint64_t deadline = event_deadline(2000);
        for (;;) {
            uint64_t flags = event_lock();
            void *complete = virtqueue_get_buf(dev->vq, length);
            bool failed = virtqueue_faulted(dev->vq);
            if (complete || failed || timer_get_ticks() >= deadline) {
                event_unlock(flags);
                if (failed) return -STRATUM_EIO;
                *cookie = complete;
                return complete ? 0 : -STRATUM_ETIMEDOUT;
            }
            event_wait_uninterruptible(dev, 0, deadline, flags);
        }
    }
    /* Bootstrap and the pre-scheduler driver probes run on the idle stack. */
    for (uint64_t attempts = 0; attempts < 10000000ULL; attempts++) {
        void *complete = virtqueue_get_buf(dev->vq, length);
        if (complete) { *cookie = complete; return 0; }
        if (virtqueue_faulted(dev->vq)) return -STRATUM_EIO;
        cpu_pause();
    }
    return -STRATUM_ETIMEDOUT;
}

static int64_t submit_request(virtio_blk_dev_t *dev, uint32_t type, uint64_t sector,
                              uint32_t bytes, void *buf) {
    request_header = (virtio_blk_req_hdr_t){ .type = type, .sector = sector };
    request_status = 0xFF;
    if (bytes && type == VIRTIO_BLK_T_OUT) memcpy(request_data, buf, bytes);

    vring_buf_t buffers[3] = {
        { .phys_addr = virt_to_phys(&request_header), .len = sizeof(request_header) },
    };
    unsigned out = 1, in = 0;
    if (bytes) {
        buffers[1] = (vring_buf_t){
            .phys_addr = virt_to_phys(request_data), .len = bytes, .is_write = type == VIRTIO_BLK_T_IN,
        };
        if (type == VIRTIO_BLK_T_IN) in++;
        else out++;
    }
    buffers[out + in] = (vring_buf_t){
        .phys_addr = virt_to_phys(&request_status), .len = 1, .is_write = true,
    };
    in++;
    bool interrupts = dev->irq_enabled && process_get_current();
    dev->vq->avail->flags = interrupts ? 0 : VRING_AVAIL_F_NO_INTERRUPT;
    int res = virtqueue_add_buf(dev->vq, buffers, out, in, &request_header);
    if (res != 0) return res;
    virtqueue_kick(dev->vq);

    uint32_t used = 0;
    void *cookie;
    res = wait_completion(dev, interrupts, &used, &cookie);
    if (!res && cookie != &request_header) res = -STRATUM_EIO;
    trace_emit(TRACE_EVENT_BLOCK_IO, sector, bytes, type, (uint64_t)(int64_t)res);
    if (res) {
        dev->failed = true;
        if (res == -STRATUM_ETIMEDOUT) kprintf("[VIRTIO-BLK] Request timed out at sector %lu.\n", sector);
        return res;
    }
    if (request_status != VIRTIO_BLK_S_OK ||
        used != (type == VIRTIO_BLK_T_IN ? bytes + 1 : 1)) return -STRATUM_EIO;
    if (bytes && type == VIRTIO_BLK_T_IN) memcpy(buf, request_data, bytes);
    return bytes;
}

/* Only contiguous reads use this bounded pipeline. The caller still holds
 * dev->lock, so writes, flushes, queue reset and all static DMA slots have one
 * owner. Completions can arrive in any order; copy only the successful prefix.
 */
static int64_t submit_read_batch(virtio_blk_dev_t *dev, uint64_t sector,
                                 uint32_t sectors, void *buf) {
    const bool interrupts = dev->irq_enabled && process_get_current();
    dev->vq->avail->flags = interrupts ? 0 : VRING_AVAIL_F_NO_INTERRUPT;
    unsigned queued = 0;
    int error = 0;
    while (sectors && queued < READ_BATCH_SLOTS) {
        read_slot_t *slot = &read_slots[queued];
        const uint32_t count = sectors > PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE
            ? PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE : sectors;
        slot->header = (virtio_blk_req_hdr_t){ .type = VIRTIO_BLK_T_IN, .sector = sector };
        slot->status = 0xff;
        slot->seen = slot->ok = false;
        slot->bytes = count * VIRTIO_BLK_SECTOR_SIZE;
        vring_buf_t buffers[] = {
            { .phys_addr = virt_to_phys(&slot->header), .len = sizeof(slot->header) },
            { .phys_addr = virt_to_phys(slot->data), .len = slot->bytes, .is_write = true },
            { .phys_addr = virt_to_phys(&slot->status), .len = 1, .is_write = true },
        };
        error = virtqueue_add_buf(dev->vq, buffers, 1, 2, &slot->header);
        if (error) break;
        queued++;
        sector += count;
        sectors -= count;
    }
    if (!queued) {
        if (virtqueue_faulted(dev->vq)) dev->failed = true;
        return error ? error : -STRATUM_EIO;
    }

    /* All published chains are owned until their completions are consumed. */
    virtqueue_kick(dev->vq);
    for (unsigned done = 0; done < queued; done++) {
        uint32_t used = 0;
        void *cookie;
        int res = wait_completion(dev, interrupts, &used, &cookie);
        if (res) {
            dev->failed = true;
            if (res == -STRATUM_ETIMEDOUT) kprintf("[VIRTIO-BLK] Read batch timed out.\n");
            error = res;
            break;
        }
        read_slot_t *slot = NULL;
        for (unsigned i = 0; i < queued; i++) {
            if (cookie == &read_slots[i].header) {
                slot = &read_slots[i];
                break;
            }
        }
        if (!slot || slot->seen) {
            dev->failed = true;
            error = -STRATUM_EIO;
            break;
        }
        slot->seen = true;
        slot->ok = slot->status == VIRTIO_BLK_S_OK && used == slot->bytes + 1;
        trace_emit(TRACE_EVENT_BLOCK_IO, slot->header.sector, slot->bytes,
                   VIRTIO_BLK_T_IN, slot->ok ? 0 : (uint64_t)(int64_t)-STRATUM_EIO);
        if (!slot->ok && !error) error = -STRATUM_EIO;
    }
    uint64_t completed = 0;
    for (unsigned i = 0; i < queued; i++) {
        read_slot_t *slot = &read_slots[i];
        if (!slot->seen || !slot->ok) break;
        memcpy((uint8_t *)buf + completed, slot->data, slot->bytes);
        completed += slot->bytes;
    }
    return completed ? (int64_t)completed : (error ? error : -STRATUM_EIO);
}

static int64_t virtio_blk_do_request(virtio_blk_dev_t *dev, uint32_t type,
                                     uint64_t sector, uint32_t count, void *buf) {
    if (!dev) return -STRATUM_EINVAL;
    if (type != VIRTIO_BLK_T_FLUSH && !count) return 0;

    mutex_lock(&dev->lock);
    int error = 0;
    if (dev->failed || !dev->vq) error = -STRATUM_EIO;
    else if (type == VIRTIO_BLK_T_FLUSH) {
        if (!(dev->vdev.negotiated_features & VIRTIO_BLK_F_FLUSH)) error = -STRATUM_ENOTSUP;
    } else if (!buf || sector >= dev->capacity_sectors || count > dev->capacity_sectors - sector) {
        error = -STRATUM_EINVAL;
    } else if (type == VIRTIO_BLK_T_OUT && dev->read_only) error = -STRATUM_EROFS;
    if (error) {
        mutex_unlock(&dev->lock);
        return error;
    }
    uint64_t completed = 0;
    int64_t result;
    do {
        uint32_t sectors = count > PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE
            ? PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE : count;
        if (type == VIRTIO_BLK_T_IN && count > sectors && dev->vq->queue_size >= 6) {
            uint32_t slots = dev->vq->queue_size / 3;
            if (slots > READ_BATCH_SLOTS) slots = READ_BATCH_SLOTS;
            uint32_t limit = slots * (PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE);
            sectors = count < limit ? count : limit;
            result = submit_read_batch(dev, sector, sectors, (uint8_t *)buf + completed);
        } else {
            result = submit_request(dev, type, sector, sectors * VIRTIO_BLK_SECTOR_SIZE,
                                    buf ? (uint8_t *)buf + completed : NULL);
        }
        if (result < 0) break;
        completed += (uint64_t)result;
        if ((uint64_t)result != (uint64_t)sectors * VIRTIO_BLK_SECTOR_SIZE) break;
        sector += sectors;
        count -= sectors;
    } while (count);
    if (dev->failed) {
        /* Never replay an operation whose outcome is unknown. */
        int reset = reset_locked(dev);
        if (reset) kprintf("[VIRTIO-BLK] Recovery failed: %d.\n", reset);
    }
    mutex_unlock(&dev->lock);
    return completed ? (int64_t)completed : result;
}

int64_t virtio_blk_read(virtio_blk_dev_t *dev, uint64_t sector, uint32_t count, void *buf) {
    return virtio_blk_do_request(dev, VIRTIO_BLK_T_IN, sector, count, buf);
}

int64_t virtio_blk_write(virtio_blk_dev_t *dev, uint64_t sector, uint32_t count, const void *buf) {
    return virtio_blk_do_request(dev, VIRTIO_BLK_T_OUT, sector, count, (void *)buf);
}

int virtio_blk_flush(virtio_blk_dev_t *dev) {
    if (!dev) return -STRATUM_ENOTSUP;
    int64_t res = virtio_blk_do_request(dev, VIRTIO_BLK_T_FLUSH, 0, 0, NULL);
    return (res >= 0) ? 0 : (int)res;
}

static int configure_block(virtio_blk_dev_t *dev) {
    /* Negotiate supported features */
    uint64_t features = VIRTIO_BLK_F_BLK_SIZE | VIRTIO_BLK_F_FLUSH | VIRTIO_BLK_F_RO;
    int res = virtio_negotiate_features(&dev->vdev, features);
    if (res != 0) return res;

    /* Setup request virtqueue (queue index 0) */
    dev->vq = virtio_setup_queue(&dev->vdev, 0);
    if (!dev->vq) {
        kprintf("[VIRTIO-BLK] Failed to setup request virtqueue 0!\n");
        return -STRATUM_ENOMEM;
    }

    /* Read device capacity and block size */
    if (dev->vdev.is_modern && dev->vdev.device_cfg) {
        volatile virtio_blk_config_t *cfg = (volatile virtio_blk_config_t *)dev->vdev.device_cfg;
        dev->capacity_sectors = cfg->capacity;
        dev->block_size = (dev->vdev.negotiated_features & VIRTIO_BLK_F_BLK_SIZE) ? cfg->blk_size : 512;
    } else {
        uint32_t lo = inl((uint16_t)(dev->vdev.io_base + 0x14));
        uint32_t hi = inl((uint16_t)(dev->vdev.io_base + 0x18));
        dev->capacity_sectors = ((uint64_t)hi << 32) | lo;
        dev->block_size = 512;
    }

    dev->read_only = (dev->vdev.negotiated_features & VIRTIO_BLK_F_RO) != 0;

    dev->irq_enabled = virtio_queue_msix(&dev->vdev, 0, VEC_VIRTIO_BLK, dev->irq_apic);
    if (dev->irq_enabled) kprintf("[VIRTIO-BLK] MSI-X completion vector 0x%x.\n", VEC_VIRTIO_BLK);
    /* Mark driver as operational */
    virtio_driver_ok(&dev->vdev);
    return 0;
}

static int reset_locked(virtio_blk_dev_t *dev) {
    dev->failed = true;
    int res = virtio_reset_device(&dev->vdev);
    if (res) return res;
    dev->vq = NULL;
    res = configure_block(dev);
    if (!res) dev->failed = false;
    return res;
}

int virtio_blk_reset(virtio_blk_dev_t *dev) {
    if (!dev) return -STRATUM_EINVAL;
    mutex_lock(&dev->lock);
    int res = reset_locked(dev);
    mutex_unlock(&dev->lock);
    return res;
}

int virtio_blk_init(void) {
    pci_device_t *pci_dev = pci_find_device(0x1AF4, VIRTIO_BLK_PCI_MODERN_DEVICE_ID);
    if (!pci_dev) {
        pci_dev = pci_find_device(0x1AF4, VIRTIO_BLK_PCI_LEGACY_DEVICE_ID);
    }

    if (!pci_dev) {
        kprintf("[VIRTIO-BLK] No Virtio-blk PCI device detected.\n");
        return -STRATUM_ENODEV;
    }

    virtio_blk_dev_t *dev = &g_primary_blk;
    memset(dev, 0, sizeof(virtio_blk_dev_t));
    mutex_init(&dev->lock);
    dev->irq_apic = (uint8_t)lapic_get_id();
    register_interrupt_handler(VEC_VIRTIO_BLK, block_irq);

    int res = virtio_probe_device(pci_dev, &dev->vdev);
    if (res != 0) {
        kprintf("[VIRTIO-BLK] Failed to probe virtio device: %d\n", res);
        return res;
    }

    res = configure_block(dev);
    if (res) return res;
    g_primary_blk_registered = true;

    kprintf("[VIRTIO-BLK] Block device initialized: capacity=%lu sectors (%lu MiB, block_size=%u, ro=%u)\n",
            dev->capacity_sectors,
            (dev->capacity_sectors * VIRTIO_BLK_SECTOR_SIZE) / (1024 * 1024),
            dev->block_size, dev->read_only);

    return 0;
}
