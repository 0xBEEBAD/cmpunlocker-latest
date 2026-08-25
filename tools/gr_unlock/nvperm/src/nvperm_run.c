#define _GNU_SOURCE
#include "core_abi.h"
#include "elf_loader.h"
#include "nvperm_ioctl.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CMP90HX_DEVICE_ID 0x220dU
#define NV_PMC_BOOT_0 0x00000000U
#define BOOT0_ARCH_MASK (0x1fU << 24)
#define BOOT0_ARCH_GA10X (0x17U << 24)
#define BOOT0_IMPL_MASK (0x0fU << 20)
#define BOOT0_IMPL_GA102 (0x02U << 20)
#define FB_WINDOW_SIZE 0x10000000ULL
#define PAGE_SIZE 4096ULL

enum requested_mode {
    REQUEST_INSPECT,
    REQUEST_FULL,
    REQUEST_COMPUTE,
    REQUEST_GRAPHICS,
    REQUEST_GR_RESET,
    REQUEST_GR_ACR
};

struct dma_slot {
    int used;
    uint32_t id;
    uint64_t size;
    uint64_t dma_addr;
    void *virt;
};

struct platform_gpu {
    int fd;
    struct nvperm_dev_info info;
    struct dma_slot dma[NVPERM_DMA_MAX];
};

uint32_t SYSVABI ioread32(const volatile void *address)
{
    uint32_t value = *(const volatile uint32_t *)address;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return value;
}

void SYSVABI iowrite32(uint32_t value, volatile void *address)
{
    *(volatile uint32_t *)address = value;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void SYSVABI memcpy_toio(volatile void *destination, const void *source,
                         size_t size)
{
    volatile uint8_t *dst = (volatile uint8_t *)destination;
    const uint8_t *src = (const uint8_t *)source;
    while (size--)
        *dst++ = *src++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void SYSVABI gpu_log(struct gpu_dev *g, const char *format, ...)
{
    char buffer[1024];
    va_list args;
    (void)g;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    fputs("[core] ", stdout);
    fputs(buffer, stdout);
    fflush(stdout);
}

static void *SYSVABI host_alloc(struct gpu_dev *g, size_t size)
{
    void *memory;
    (void)g;
    memory = calloc(1, size ? size : 1);
    return memory;
}

static void SYSVABI host_free(struct gpu_dev *g, void *memory)
{
    (void)g;
    free(memory);
}

static void *map_dma(struct platform_gpu *platform, uint32_t id, size_t size)
{
    off_t offset = (off_t)(NVPERM_MMAP_DMA_BASE + id) * (off_t)PAGE_SIZE;
    void *virt = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                      platform->fd, offset);
    if (virt == MAP_FAILED)
        return 0;
    return virt;
}

static void *SYSVABI dma_alloc_low(struct gpu_dev *g, size_t size,
                                   uint64_t *physical)
{
    struct platform_gpu *platform = (struct platform_gpu *)g->platform_data;
    struct nvperm_dma_req req;
    struct dma_slot *slot = 0;
    int i;

    if (!physical || !size)
        return 0;
    memset(&req, 0, sizeof(req));
    req.size = size;
    for (i = 0; i < NVPERM_DMA_MAX; i++) {
        if (!platform->dma[i].used) {
            slot = &platform->dma[i];
            break;
        }
    }
    if (!slot)
        return 0;
    if (ioctl(platform->fd, NVPERM_IOC_DMA_ALLOC, &req))
        return 0;
    slot->virt = map_dma(platform, req.id, (size_t)req.size);
    if (!slot->virt) {
        ioctl(platform->fd, NVPERM_IOC_DMA_FREE, &req);
        return 0;
    }
    slot->used = 1;
    slot->id = req.id;
    slot->size = req.size;
    slot->dma_addr = req.dma_addr;
    *physical = req.dma_addr;
    return slot->virt;
}

static void SYSVABI dma_free(struct gpu_dev *g, void *memory, size_t size,
                             uint64_t physical)
{
    struct platform_gpu *platform = (struct platform_gpu *)g->platform_data;
    struct nvperm_dma_req req;
    int i;
    (void)size;
    (void)physical;
    for (i = 0; i < NVPERM_DMA_MAX; i++) {
        struct dma_slot *slot = &platform->dma[i];
        if (!slot->used || slot->virt != memory)
            continue;
        munmap(slot->virt, (size_t)slot->size);
        memset(&req, 0, sizeof(req));
        req.id = slot->id;
        ioctl(platform->fd, NVPERM_IOC_DMA_FREE, &req);
        memset(slot, 0, sizeof(*slot));
        return;
    }
}

static int SYSVABI pci_cfg_read32(struct gpu_dev *g, unsigned offset,
                                  uint32_t *value)
{
    struct platform_gpu *platform = (struct platform_gpu *)g->platform_data;
    struct nvperm_pci_rw req;
    if (!value)
        return -1;
    memset(&req, 0, sizeof(req));
    req.offset = offset;
    if (ioctl(platform->fd, NVPERM_IOC_PCI_READ32, &req))
        return -1;
    *value = req.value;
    return 0;
}

static void SYSVABI delay_ms(unsigned milliseconds)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(milliseconds / 1000U);
    ts.tv_nsec = (long)(milliseconds % 1000U) * 1000000L;
    while (nanosleep(&ts, &ts) && errno == EINTR)
        ;
}

static int SYSVABI secondary_bus_reset(struct gpu_dev *g)
{
    struct platform_gpu *platform = (struct platform_gpu *)g->platform_data;
    gpu_log(g, "SBR via %04x:%02x:%02x.%u; settling 8 seconds\n",
            platform->info.bridge_segment, platform->info.bridge_bus,
            platform->info.bridge_device, platform->info.bridge_function);
    if (ioctl(platform->fd, NVPERM_IOC_SBR))
        return -1;
    return 0;
}

static int dual_sbr(struct gpu_dev *g)
{
    if (g->secondary_bus_reset(g))
        return -1;
    if (g->secondary_bus_reset(g))
        return -1;
    gpu_log(g, "dual SBR complete\n");
    return 0;
}

static int run_one(struct core_image *core, struct gpu_dev *gpu, int mode,
                   const char *name, int reset_after)
{
    int result;
    printf("\n== %s ==\n", name);
    fflush(stdout);
    result = core->do_permissive(gpu, mode);
    if (result) {
        printf("%s failed: %d\n", name, result);
        return result;
    }
    if (reset_after && dual_sbr(gpu)) {
        printf("%s completed, but required dual SBR failed\n", name);
        return -1;
    }
    printf("%s complete\n", name);
    return 0;
}

static int run_requested(enum requested_mode request, struct core_image *core,
                         struct gpu_dev *gpu)
{
    if (request == REQUEST_INSPECT)
        return run_one(core, gpu, NVPERM_MODE_GR_INSPECT,
                       "read-only inspect", 0);
    if (request == REQUEST_COMPUTE)
        return run_one(core, gpu, NVPERM_MODE_COMPUTE, "compute", 1);
    if (request == REQUEST_GRAPHICS)
        return run_one(core, gpu, NVPERM_MODE_GRAPHICS, "graphics", 1);
    if (request == REQUEST_GR_RESET)
        return run_one(core, gpu, NVPERM_MODE_GR_RESET, "gr-reset", 1);
    if (request == REQUEST_GR_ACR)
        return run_one(core, gpu, NVPERM_MODE_GR_ACR, "gr-acr", 0);

    printf("\nEstablishing a clean initial SEC2 session...\n");
    if (dual_sbr(gpu))
        return -1;
    if (run_one(core, gpu, NVPERM_MODE_COMPUTE, "compute", 1))
        return -1;
    if (run_one(core, gpu, NVPERM_MODE_GRAPHICS, "graphics", 1))
        return -1;
    if (run_one(core, gpu, NVPERM_MODE_GR_RESET, "gr-reset", 1))
        return -1;
    if (run_one(core, gpu, NVPERM_MODE_GR_ACR, "gr-acr", 0))
        return -1;
    return 0;
}

static enum requested_mode parse_mode(int argc, char **argv)
{
    const char *word = "inspect";
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--core") == 0) {
            i++;
            continue;
        }
        word = argv[i];
    }
    if (strcmp(word, "full") == 0)
        return REQUEST_FULL;
    if (strcmp(word, "compute") == 0)
        return REQUEST_COMPUTE;
    if (strcmp(word, "graphics") == 0)
        return REQUEST_GRAPHICS;
    if (strcmp(word, "gr-reset") == 0)
        return REQUEST_GR_RESET;
    if (strcmp(word, "gr-acr") == 0)
        return REQUEST_GR_ACR;
    return REQUEST_INSPECT;
}

static const char *core_path_from_args(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], "--core") == 0)
            return argv[i + 1];
    }
    return 0;
}

static int load_file(const char *path, uint8_t **data, size_t *size)
{
    FILE *file = fopen(path, "rb");
    uint8_t *buffer;
    long length;
    if (!file)
        return -1;
    if (fseek(file, 0, SEEK_END)) {
        fclose(file);
        return -1;
    }
    length = ftell(file);
    if (length <= 0) {
        fclose(file);
        return -1;
    }
    if (fseek(file, 0, SEEK_SET)) {
        fclose(file);
        return -1;
    }
    buffer = malloc((size_t)length);
    if (!buffer) {
        fclose(file);
        return -1;
    }
    if (fread(buffer, 1, (size_t)length, file) != (size_t)length) {
        free(buffer);
        fclose(file);
        return -1;
    }
    fclose(file);
    *data = buffer;
    *size = (size_t)length;
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--core nvpermissive-core.o] "
            "inspect|full|compute|graphics|gr-reset|gr-acr\n",
            argv0);
}

int main(int argc, char **argv)
{
    struct platform_gpu platform;
    struct core_image core;
    struct gpu_dev gpu;
    enum requested_mode request;
    const char *core_path;
    uint8_t *elf = 0;
    size_t elf_size = 0;
    uint32_t boot0;
    int result = 1;
    long page;

    memset(&platform, 0, sizeof(platform));
    memset(&core, 0, sizeof(core));
    memset(&gpu, 0, sizeof(gpu));
    platform.fd = -1;
    request = parse_mode(argc, argv);
    core_path = core_path_from_args(argc, argv);
    if (!core_path)
        core_path = "vendor/nvpermissive-core.o";
    if (argc > 1 && strcmp(argv[1], "-h") == 0) {
        usage(argv[0]);
        return 2;
    }

    printf("CMP90HX Linux NVPermissive host\n");
    printf("Target: NVIDIA 10de:220d only. Default mode is read-only inspect.\n\n");

    page = sysconf(_SC_PAGESIZE);
    if (page != (long)PAGE_SIZE) {
        fprintf(stderr, "error: PAGE_SIZE is %ld, expected %llu\n",
                page, (unsigned long long)PAGE_SIZE);
        return 1;
    }

    if (load_file(core_path, &elf, &elf_size)) {
        fprintf(stderr, "error: cannot read core %s: %s\n",
                core_path, strerror(errno));
        return 1;
    }
    if (load_nvpermissive_core(elf, elf_size, &core)) {
        fprintf(stderr, "error: failed to relocate NVPermissive core below 2 GiB\n");
        goto out;
    }
    printf("Core loaded below 2 GiB: %s\n",
           core.version ? core.version : "version unavailable");

    platform.fd = open("/dev/nvperm", O_RDWR);
    if (platform.fd < 0) {
        fprintf(stderr, "error: open /dev/nvperm: %s\n", strerror(errno));
        fprintf(stderr, "       load nvperm_host.ko after unbinding 10de:220d from nvidia\n");
        goto out;
    }
    if (ioctl(platform.fd, NVPERM_IOC_INFO, &platform.info)) {
        fprintf(stderr, "error: NVPERM_IOC_INFO: %s\n", strerror(errno));
        goto out;
    }

    printf("GPU %04x:%02x:%02x.%u 10de:220d\n",
           platform.info.segment, platform.info.bus,
           platform.info.device, platform.info.function);
    printf("Upstream bridge %04x:%02x:%02x.%u\n",
           platform.info.bridge_segment, platform.info.bridge_bus,
           platform.info.bridge_device, platform.info.bridge_function);
    printf("BAR0=0x%llx BAR1=0x%llx\n",
           (unsigned long long)platform.info.bar0_phys,
           (unsigned long long)platform.info.bar1_phys);

    gpu.mmio = mmap(0, platform.info.bar0_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED, platform.fd,
                    (off_t)NVPERM_MMAP_BAR0 * (off_t)PAGE_SIZE);
    gpu.fb_mmio = mmap(0, platform.info.bar1_size, PROT_READ | PROT_WRITE,
                       MAP_SHARED, platform.fd,
                       (off_t)NVPERM_MMAP_BAR1 * (off_t)PAGE_SIZE);
    if (gpu.mmio == MAP_FAILED || gpu.fb_mmio == MAP_FAILED) {
        fprintf(stderr, "error: mmap GPU BARs: %s\n", strerror(errno));
        goto out;
    }

    boot0 = ioread32((const volatile void *)((uintptr_t)gpu.mmio + NV_PMC_BOOT_0));
    printf("BOOT0=0x%08x\n", boot0);
    if ((boot0 & BOOT0_ARCH_MASK) != BOOT0_ARCH_GA10X ||
        (boot0 & BOOT0_IMPL_MASK) != BOOT0_IMPL_GA102) {
        fprintf(stderr, "BOOT0 is not GA102. No core write was attempted.\n");
        goto out;
    }

    gpu.pci_device_id = CMP90HX_DEVICE_ID;
    gpu.fb_base = 0;
    gpu.fb_map_size = FB_WINDOW_SIZE;
    gpu.host_alloc = host_alloc;
    gpu.host_free = host_free;
    gpu.dma_alloc = dma_alloc_low;
    gpu.dma_free = dma_free;
    gpu.dma_alloc_low = dma_alloc_low;
    gpu.pci_cfg_read32 = pci_cfg_read32;
    gpu.delay_ms = delay_ms;
    gpu.secondary_bus_reset = secondary_bus_reset;
    gpu.log = gpu_log;
    gpu.platform_data = &platform;

    result = run_requested(request, &core, &gpu);
    if (result) {
        printf("\nFAILED (%d). Power the machine fully off before retrying.\n",
               result);
        result = 1;
        goto out;
    }
    if (request == REQUEST_INSPECT) {
        printf("\nInspect completed. No unlock mode was requested.\n");
    } else {
        printf("\nUNLOCK SEQUENCE COMPLETED.\n");
        printf("Reload the patched NVIDIA driver without powering off.\n");
        printf("PCIe Gen2 persistence is not implemented in this build.\n");
    }
    result = 0;

out:
    if (gpu.mmio && gpu.mmio != MAP_FAILED)
        munmap((void *)gpu.mmio, platform.info.bar0_size);
    if (gpu.fb_mmio && gpu.fb_mmio != MAP_FAILED)
        munmap(gpu.fb_mmio, platform.info.bar1_size);
    if (platform.fd >= 0)
        close(platform.fd);
    unload_nvpermissive_core(&core);
    free(elf);
    return result;
}
