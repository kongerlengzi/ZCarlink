#include "mem_pool.h"

int ce_ring_init(CE_RING_BUF *rb, uint32_t capacity) {
    if (!rb || capacity < 64) {
        return -1;
    }
    memset(rb, 0, sizeof(*rb));
    rb->data = (uint8_t *)VirtualAlloc(NULL, capacity, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rb->data) {
        return -1;
    }
    rb->capacity = capacity;
    rb->head = 0;
    rb->tail = 0;
    InitializeCriticalSection(&rb->lock);
    return 0;
}

void ce_ring_destroy(CE_RING_BUF *rb) {
    if (!rb) return;
    DeleteCriticalSection(&rb->lock);
    if (rb->data) {
        VirtualFree(rb->data, 0, MEM_RELEASE);
        rb->data = NULL;
    }
    rb->capacity = 0;
    rb->head = 0;
    rb->tail = 0;
}

void ce_ring_reset(CE_RING_BUF *rb) {
    if (!rb) return;
    EnterCriticalSection(&rb->lock);
    rb->head = 0;
    rb->tail = 0;
    LeaveCriticalSection(&rb->lock);
}

uint32_t ce_ring_readable(const CE_RING_BUF *rb) {
    uint32_t h, t;
    if (!rb || !rb->data) return 0;
    h = rb->head;
    t = rb->tail;
    if (h >= t) {
        return h - t;
    }
    return rb->capacity - t + h;
}

uint32_t ce_ring_writable(const CE_RING_BUF *rb) {
    if (!rb || !rb->data) return 0;
    return (rb->capacity - 1) - ce_ring_readable(rb);
}

uint32_t ce_ring_write(CE_RING_BUF *rb, const uint8_t *src, uint32_t len) {
    uint32_t avail, to_write, first, second;
    if (!rb || !rb->data || !src || len == 0) return 0;

    EnterCriticalSection(&rb->lock);
    avail = ce_ring_writable(rb);
    to_write = (len < avail) ? len : avail;
    if (to_write > 0) {
        first = rb->capacity - rb->head;
        if (first > to_write) first = to_write;
        memcpy(rb->data + rb->head, src, first);
        second = to_write - first;
        if (second > 0) {
            memcpy(rb->data, src + first, second);
        }
        rb->head = (rb->head + to_write) % rb->capacity;
    }
    LeaveCriticalSection(&rb->lock);
    return to_write;
}

uint32_t ce_ring_read(CE_RING_BUF *rb, uint8_t *dst, uint32_t len) {
    uint32_t avail, to_read, first, second;
    if (!rb || !rb->data || !dst || len == 0) return 0;

    EnterCriticalSection(&rb->lock);
    avail = ce_ring_readable(rb);
    to_read = (len < avail) ? len : avail;
    if (to_read > 0) {
        first = rb->capacity - rb->tail;
        if (first > to_read) first = to_read;
        memcpy(dst, rb->data + rb->tail, first);
        second = to_read - first;
        if (second > 0) {
            memcpy(dst + first, rb->data, second);
        }
        rb->tail = (rb->tail + to_read) % rb->capacity;
    }
    LeaveCriticalSection(&rb->lock);
    return to_read;
}

uint32_t ce_ring_peek(const CE_RING_BUF *rb, uint8_t *dst, uint32_t len) {
    uint32_t avail, to_read, first, second;
    CE_RING_BUF *mrb = (CE_RING_BUF *)rb;
    if (!rb || !rb->data || !dst || len == 0) return 0;

    EnterCriticalSection(&mrb->lock);
    avail = ce_ring_readable(rb);
    to_read = (len < avail) ? len : avail;
    if (to_read > 0) {
        first = rb->capacity - rb->tail;
        if (first > to_read) first = to_read;
        memcpy(dst, rb->data + rb->tail, first);
        second = to_read - first;
        if (second > 0) {
            memcpy(dst + first, rb->data, second);
        }
    }
    LeaveCriticalSection(&mrb->lock);
    return to_read;
}

void ce_ring_skip(CE_RING_BUF *rb, uint32_t len) {
    uint32_t avail, skip;
    if (!rb || !rb->data || len == 0) return;

    EnterCriticalSection(&rb->lock);
    avail = ce_ring_readable(rb);
    skip = (len < avail) ? len : avail;
    rb->tail = (rb->tail + skip) % rb->capacity;
    LeaveCriticalSection(&rb->lock);
}

int ce_frame_pool_init(CE_FRAME_POOL *pool, uint32_t video_buf_kb) {
    uint32_t video_bytes;
    if (!pool) return -1;
    memset(pool, 0, sizeof(*pool));

    if (video_buf_kb < 128) video_buf_kb = 128;
    if (video_buf_kb > 1024) video_buf_kb = 1024;
    video_bytes = video_buf_kb * 1024;

    pool->video_rx_buf = (uint8_t *)VirtualAlloc(NULL, video_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#ifndef ZCARLINK_NO_WIFI
    /* 控制包缓冲仅 Wi-Fi/CarLife 协议使用；USB 精简版不分配，省 32KB */
    pool->ctrl_tx_buf  = (uint8_t *)VirtualAlloc(NULL, CE_CTRL_PKT_MAX_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    pool->ctrl_rx_buf  = (uint8_t *)VirtualAlloc(NULL, CE_CTRL_PKT_MAX_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pool->video_rx_buf || !pool->ctrl_tx_buf || !pool->ctrl_rx_buf) {
        ce_frame_pool_destroy(pool);
        return -1;
    }
    pool->ctrl_tx_cap  = CE_CTRL_PKT_MAX_BYTES;
    pool->ctrl_rx_cap  = CE_CTRL_PKT_MAX_BYTES;
#else
    if (!pool->video_rx_buf) {
        ce_frame_pool_destroy(pool);
        return -1;
    }
#endif

    pool->video_rx_cap = video_bytes;
    return 0;
}

void ce_frame_pool_destroy(CE_FRAME_POOL *pool) {
    if (!pool) return;
    if (pool->video_rx_buf) { VirtualFree(pool->video_rx_buf, 0, MEM_RELEASE); pool->video_rx_buf = NULL; }
    if (pool->ctrl_tx_buf)  { VirtualFree(pool->ctrl_tx_buf, 0, MEM_RELEASE);  pool->ctrl_tx_buf = NULL; }
    if (pool->ctrl_rx_buf)  { VirtualFree(pool->ctrl_rx_buf, 0, MEM_RELEASE);  pool->ctrl_rx_buf = NULL; }
    pool->video_rx_cap = 0;
    pool->ctrl_tx_cap  = 0;
    pool->ctrl_rx_cap  = 0;
}
