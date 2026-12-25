/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests: of an entry of a task's map, what VtHost.cpp reads. */
#ifndef OPD_HOST_VM_REGION_H
#define OPD_HOST_VM_REGION_H
#include "VtHostKernel.h"
struct vm_region_submap_short_info_data_64_t { uint64_t offset; uint32_t object_id; int is_submap; };
typedef int *vm_region_submap_info_64_t;
enum : uint32_t { VM_REGION_SUBMAP_SHORT_INFO_COUNT_64 = sizeof(vm_region_submap_short_info_data_64_t) / sizeof(int) };
#endif
