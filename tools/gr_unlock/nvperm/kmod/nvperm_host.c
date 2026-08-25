#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "nvperm_ioctl.h"

#define DRV_NAME "nvperm_host"
#define CMP_VENDOR 0x10de
#define CMP90HX_DEVICE 0x220d

struct nvperm_dma {
    void *virt;
    dma_addr_t dma;
    size_t size;
};

struct nvperm_device {
    struct pci_dev *pdev;
    struct pci_dev *bridge;
    struct miscdevice misc;
    struct mutex lock;
    struct nvperm_dma dma[NVPERM_DMA_MAX];
    u32 saved_bars[6];
    u16 saved_command;
    bool opened;
};

static struct nvperm_device *g_nvperm;
static bool allow_unsafe_sbr;
module_param(allow_unsafe_sbr, bool, 0644);
MODULE_PARM_DESC(allow_unsafe_sbr,
                 "Allow SBR even if storage/network shares the secondary bus");

static int nvperm_open(struct inode *inode, struct file *file)
{
    struct nvperm_device *nd = g_nvperm;

    (void)inode;
    if (!nd)
        return -ENODEV;
    mutex_lock(&nd->lock);
    if (nd->opened) {
        mutex_unlock(&nd->lock);
        return -EBUSY;
    }
    nd->opened = true;
    file->private_data = nd;
    mutex_unlock(&nd->lock);
    return 0;
}

static int nvperm_release(struct inode *inode, struct file *file)
{
    struct nvperm_device *nd = file->private_data;
    int i;

    (void)inode;
    if (!nd)
        return 0;
    mutex_lock(&nd->lock);
    for (i = 0; i < NVPERM_DMA_MAX; i++) {
        if (!nd->dma[i].virt)
            continue;
        dma_free_coherent(&nd->pdev->dev, nd->dma[i].size,
                          nd->dma[i].virt, nd->dma[i].dma);
        memset(&nd->dma[i], 0, sizeof(nd->dma[i]));
    }
    nd->opened = false;
    mutex_unlock(&nd->lock);
    return 0;
}

static int copy_info(struct nvperm_device *nd, struct nvperm_dev_info *info)
{
    struct pci_dev *pdev = nd->pdev;
    struct pci_dev *bridge = nd->bridge;

    memset(info, 0, sizeof(*info));
    info->segment = pci_domain_nr(pdev->bus);
    info->bus = pdev->bus->number;
    info->device = PCI_SLOT(pdev->devfn);
    info->function = PCI_FUNC(pdev->devfn);
    info->bar0_phys = pci_resource_start(pdev, 0);
    info->bar1_phys = pci_resource_start(pdev, 1);
    info->bar0_size = pci_resource_len(pdev, 0);
    info->bar1_size = pci_resource_len(pdev, 1);
    if (bridge) {
        info->bridge_segment = pci_domain_nr(bridge->bus);
        info->bridge_bus = bridge->bus->number;
        info->bridge_device = PCI_SLOT(bridge->devfn);
        info->bridge_function = PCI_FUNC(bridge->devfn);
    }
    return 0;
}

static int bus_has_unsafe_peers(struct nvperm_device *nd)
{
    struct pci_dev *dev;

    if (allow_unsafe_sbr)
        return 0;
    list_for_each_entry(dev, &nd->pdev->bus->devices, bus_list) {
        u8 base = dev->class >> 16;

        if (dev == nd->pdev)
            continue;
        if (base == PCI_BASE_CLASS_STORAGE || base == PCI_BASE_CLASS_NETWORK) {
            dev_err(&nd->pdev->dev,
                    "refusing SBR: peer %s class 0x%06x shares the bus\n",
                    pci_name(dev), dev->class);
            return -EPERM;
        }
    }
    return 0;
}

static int nvperm_sbr(struct nvperm_device *nd)
{
    struct pci_dev *bridge = nd->bridge;
    struct pci_dev *pdev = nd->pdev;
    u16 control, asserted, restored;
    u16 vendor;
    int i;
    int err;

    if (!bridge)
        return -ENODEV;
    err = bus_has_unsafe_peers(nd);
    if (err)
        return err;

    for (i = 0; i < 6; i++)
        pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0 + i * 4,
                              &nd->saved_bars[i]);
    pci_read_config_word(pdev, PCI_COMMAND, &nd->saved_command);

    pci_read_config_word(bridge, PCI_BRIDGE_CONTROL, &control);
    asserted = control | PCI_BRIDGE_CTL_BUS_RESET;
    restored = control & ~PCI_BRIDGE_CTL_BUS_RESET;
    pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, asserted);
    msleep(100);
    pci_write_config_word(bridge, PCI_BRIDGE_CONTROL, restored);
    msleep(1000);

    for (i = 0; i < 6; i++)
        pci_write_config_dword(pdev, PCI_BASE_ADDRESS_0 + i * 4,
                               nd->saved_bars[i]);
    nd->saved_command |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    pci_write_config_word(pdev, PCI_COMMAND, nd->saved_command);
    msleep(8000);

    pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor);
    if (vendor != CMP_VENDOR)
        return -EIO;
    return 0;
}

static int nvperm_dma_alloc(struct nvperm_device *nd, struct nvperm_dma_req *req)
{
    int i;

    if (!req->size || req->size > (16UL << 20))
        return -EINVAL;
    req->size = PAGE_ALIGN(req->size);
    for (i = 0; i < NVPERM_DMA_MAX; i++) {
        if (nd->dma[i].virt)
            continue;
        nd->dma[i].virt = dma_alloc_coherent(&nd->pdev->dev, req->size,
                                             &nd->dma[i].dma,
                                             GFP_KERNEL | GFP_DMA32);
        if (!nd->dma[i].virt)
            return -ENOMEM;
        nd->dma[i].size = req->size;
        req->id = i;
        req->dma_addr = (u64)nd->dma[i].dma;
        return 0;
    }
    return -ENOSPC;
}

static int nvperm_dma_free(struct nvperm_device *nd, struct nvperm_dma_req *req)
{
    if (req->id >= NVPERM_DMA_MAX || !nd->dma[req->id].virt)
        return -EINVAL;
    dma_free_coherent(&nd->pdev->dev, nd->dma[req->id].size,
                      nd->dma[req->id].virt, nd->dma[req->id].dma);
    memset(&nd->dma[req->id], 0, sizeof(nd->dma[req->id]));
    return 0;
}

static long nvperm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct nvperm_device *nd = file->private_data;
    struct nvperm_dev_info info;
    struct nvperm_dma_req dma_req;
    struct nvperm_pci_rw pci_req;
    int err = 0;

    if (!nd)
        return -ENODEV;

    mutex_lock(&nd->lock);
    switch (cmd) {
    case NVPERM_IOC_INFO:
        copy_info(nd, &info);
        if (copy_to_user((void __user *)arg, &info, sizeof(info)))
            err = -EFAULT;
        break;
    case NVPERM_IOC_PCI_READ32:
        if (copy_from_user(&pci_req, (void __user *)arg, sizeof(pci_req))) {
            err = -EFAULT;
            break;
        }
        if (pci_req.offset > 4092 || (pci_req.offset & 3)) {
            err = -EINVAL;
            break;
        }
        pci_read_config_dword(nd->pdev, pci_req.offset, &pci_req.value);
        if (copy_to_user((void __user *)arg, &pci_req, sizeof(pci_req)))
            err = -EFAULT;
        break;
    case NVPERM_IOC_SBR:
        err = nvperm_sbr(nd);
        break;
    case NVPERM_IOC_DMA_ALLOC:
        if (copy_from_user(&dma_req, (void __user *)arg, sizeof(dma_req))) {
            err = -EFAULT;
            break;
        }
        err = nvperm_dma_alloc(nd, &dma_req);
        if (!err && copy_to_user((void __user *)arg, &dma_req, sizeof(dma_req)))
            err = -EFAULT;
        break;
    case NVPERM_IOC_DMA_FREE:
        if (copy_from_user(&dma_req, (void __user *)arg, sizeof(dma_req))) {
            err = -EFAULT;
            break;
        }
        err = nvperm_dma_free(nd, &dma_req);
        break;
    default:
        err = -ENOTTY;
        break;
    }
    mutex_unlock(&nd->lock);
    return err;
}

static int nvperm_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct nvperm_device *nd = file->private_data;
    unsigned long pgoff = vma->vm_pgoff;
    unsigned long size = vma->vm_end - vma->vm_start;
    unsigned long pfn;
    resource_size_t bar_size;
    int err;

    if (!nd)
        return -ENODEV;

    mutex_lock(&nd->lock);
    if (pgoff == NVPERM_MMAP_BAR0 || pgoff == NVPERM_MMAP_BAR1) {
        int bar = pgoff == NVPERM_MMAP_BAR0 ? 0 : 1;

        bar_size = pci_resource_len(nd->pdev, bar);
        if (!bar_size || size > bar_size) {
            err = -EINVAL;
            goto out;
        }
        pfn = pci_resource_start(nd->pdev, bar) >> PAGE_SHIFT;
        vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
        err = io_remap_pfn_range(vma, vma->vm_start, pfn, size,
                                 vma->vm_page_prot);
        goto out;
    }
    if (pgoff >= NVPERM_MMAP_DMA_BASE &&
        pgoff < NVPERM_MMAP_DMA_BASE + NVPERM_DMA_MAX) {
        unsigned id = (unsigned)(pgoff - NVPERM_MMAP_DMA_BASE);

        if (!nd->dma[id].virt || size > nd->dma[id].size) {
            err = -EINVAL;
            goto out;
        }
        vma->vm_pgoff = 0;
        err = dma_mmap_coherent(&nd->pdev->dev, vma, nd->dma[id].virt,
                                nd->dma[id].dma, nd->dma[id].size);
        goto out;
    }
    err = -EINVAL;
out:
    mutex_unlock(&nd->lock);
    return err;
}

static const struct file_operations nvperm_fops = {
    .owner = THIS_MODULE,
    .open = nvperm_open,
    .release = nvperm_release,
    .unlocked_ioctl = nvperm_ioctl,
    .mmap = nvperm_mmap,
    .llseek = noop_llseek,
};

static int nvperm_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct nvperm_device *nd;
    int err;

    (void)id;
    if (g_nvperm)
        return -EBUSY;

    nd = kzalloc(sizeof(*nd), GFP_KERNEL);
    if (!nd)
        return -ENOMEM;
    mutex_init(&nd->lock);
    nd->pdev = pdev;
    nd->bridge = pci_upstream_bridge(pdev);

    err = pci_enable_device(pdev);
    if (err)
        goto err_free;
    err = pci_request_regions(pdev, DRV_NAME);
    if (err)
        goto err_disable;
    pci_set_master(pdev);
    err = dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(32));
    if (err)
        dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));

    nd->misc.minor = MISC_DYNAMIC_MINOR;
    nd->misc.name = "nvperm";
    nd->misc.fops = &nvperm_fops;
    nd->misc.parent = &pdev->dev;
    err = misc_register(&nd->misc);
    if (err)
        goto err_regions;

    pci_set_drvdata(pdev, nd);
    g_nvperm = nd;
    dev_info(&pdev->dev, "bound CMP 90HX %s; /dev/nvperm ready\n",
             pci_name(pdev));
    return 0;

err_regions:
    pci_release_regions(pdev);
err_disable:
    pci_disable_device(pdev);
err_free:
    kfree(nd);
    return err;
}

static void nvperm_remove(struct pci_dev *pdev)
{
    struct nvperm_device *nd = pci_get_drvdata(pdev);
    int i;

    if (!nd)
        return;
    misc_deregister(&nd->misc);
    for (i = 0; i < NVPERM_DMA_MAX; i++) {
        if (!nd->dma[i].virt)
            continue;
        dma_free_coherent(&pdev->dev, nd->dma[i].size, nd->dma[i].virt,
                          nd->dma[i].dma);
    }
    pci_release_regions(pdev);
    pci_disable_device(pdev);
    g_nvperm = NULL;
    kfree(nd);
}

static const struct pci_device_id nvperm_ids[] = {
    { PCI_DEVICE(CMP_VENDOR, CMP90HX_DEVICE) },
    { 0, }
};
MODULE_DEVICE_TABLE(pci, nvperm_ids);

static struct pci_driver nvperm_driver = {
    .name = DRV_NAME,
    .id_table = nvperm_ids,
    .probe = nvperm_probe,
    .remove = nvperm_remove,
};

module_pci_driver(nvperm_driver);

MODULE_AUTHOR("cmpunlocker");
MODULE_DESCRIPTION("CMP 90HX NVPermissive host helper (BAR/DMA/SBR)");
MODULE_LICENSE("GPL");
