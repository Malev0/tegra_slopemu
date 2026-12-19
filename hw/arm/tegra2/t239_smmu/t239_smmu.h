/*
 * T239 research emulator: DMA translation unit (paravirtual)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_SMMU_H
#define HW_ARM_TEGRA2_T239_SMMU_H

#include "hw/sysbus.h"
#include "exec/memory.h"

#define TYPE_T239_SMMU "t239-smmu"
#define TYPE_T239_SMMU_IOMMU_MEMORY_REGION "t239-smmu-iommu-memory-region"

#define T239_SMMU_BASE    0x12000000
#define T239_SMMU_SIZE    0x1000
#define T239_SMMU_STREAMS 64

/* The address space a device with this svc::DeviceName does DMA through. */
MemoryRegion *t239_smmu_dma_region(DeviceState *smmu, int device_name);

#endif
