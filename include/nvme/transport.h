/* transport.h - what the queue layer needs from a controller: BAR0 and DMA memory. */
#ifndef NVME_TRANSPORT_H
#define NVME_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nvme_transport {
    volatile void* bar0;
    uint32_t doorbell_stride;
    void* ctx;
    /* Page-aligned memory that the controller can reach at *iova. */
    void* (*dma_map)(void* ctx, size_t len, uint64_t* iova);
    void (*dma_unmap)(void* ctx, void* ptr);
};

#ifdef __cplusplus
}
#endif

#endif /* NVME_TRANSPORT_H */
