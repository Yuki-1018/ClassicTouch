#pragma once
#include <cstdint>
#include <cstddef>

typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint32_t mach_msg_type_number_t;
typedef uintptr_t vm_address_t;
typedef size_t vm_size_t;
typedef int vm_prot_t;
typedef int vm_inherit_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;

#define KERN_SUCCESS 0
#define VM_FLAGS_ANYWHERE 1
#define VM_INHERIT_NONE 2
#define TASK_VM_INFO 22
#define TASK_VM_INFO_COUNT (sizeof(task_vm_info_data_t) / sizeof(uint32_t))

struct task_vm_info_data_t {
    uint64_t virtual_size;
    uint64_t region_count;
    uint64_t page_size;
    uint64_t resident_size;
    uint64_t resident_size_peak;
    uint64_t phys_footprint;
};
typedef uint32_t* task_info_t;

inline mach_port_t mach_task_self() { return 1; }
inline kern_return_t task_info(mach_port_t, int, task_info_t info, mach_msg_type_number_t*) {
    auto* vi = reinterpret_cast<task_vm_info_data_t*>(info);
    *vi = {};
    return KERN_SUCCESS;
}

struct mach_timebase_info_data_t {
    uint32_t numer;
    uint32_t denom;
};
typedef mach_timebase_info_data_t* mach_timebase_info_t;

extern "C" uint64_t mach_absolute_time(void);
extern "C" int mach_timebase_info(void* info);

#ifndef MADV_FREE_REUSABLE
#define MADV_FREE_REUSABLE MADV_DONTNEED
#endif
#ifndef MADV_FREE_REUSE
#define MADV_FREE_REUSE MADV_NORMAL
#endif
