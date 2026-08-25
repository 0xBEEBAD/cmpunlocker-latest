#ifndef NVPERM_IOCTL_H
#define NVPERM_IOCTL_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
#endif

#define NVPERM_IOCTL_MAGIC 0xB9
#define NVPERM_DMA_MAX 16
#define NVPERM_MMAP_BAR0 0
#define NVPERM_MMAP_BAR1 1
#define NVPERM_MMAP_DMA_BASE 0x1000

struct nvperm_dev_info {
    __u16 segment;
    __u8 bus;
    __u8 device;
    __u8 function;
    __u8 bridge_bus;
    __u8 bridge_device;
    __u8 bridge_function;
    __u16 bridge_segment;
    __u32 bar0_size;
    __u32 bar1_size;
    __u64 bar0_phys;
    __u64 bar1_phys;
};

struct nvperm_dma_req {
    __u64 size;
    __u64 dma_addr;
    __u32 id;
    __u32 reserved;
};

struct nvperm_pci_rw {
    __u32 offset;
    __u32 value;
};

#define NVPERM_IOC_INFO _IOR(NVPERM_IOCTL_MAGIC, 1, struct nvperm_dev_info)
#define NVPERM_IOC_PCI_READ32 _IOWR(NVPERM_IOCTL_MAGIC, 2, struct nvperm_pci_rw)
#define NVPERM_IOC_SBR _IO(NVPERM_IOCTL_MAGIC, 3)
#define NVPERM_IOC_DMA_ALLOC _IOWR(NVPERM_IOCTL_MAGIC, 4, struct nvperm_dma_req)
#define NVPERM_IOC_DMA_FREE _IOW(NVPERM_IOCTL_MAGIC, 5, struct nvperm_dma_req)

#endif
