// macOS memory diagnostics via Mach task_info + malloc_zone_statistics.
#include "core/MemoryStats.h"

#include <mach/mach.h>
#include <malloc/malloc.h>

#include <format>

namespace st::mem {

namespace {

double mb(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

} // namespace

Snapshot take() {
    Snapshot s;
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        s.workingSet = info.resident_size;
        s.privateWorkingSet = info.resident_size;
        s.privateCommit = info.resident_size;
    }

    task_vm_info_data_t vmInfo{};
    mach_msg_type_number_t vmCount = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vmInfo), &vmCount) == KERN_SUCCESS) {
        s.privateCommit = vmInfo.phys_footprint;
        s.privateWorkingSet = vmInfo.internal;
        s.committedPrivate = vmInfo.internal + vmInfo.compressed;
    }

    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    s.heapCommitted = stats.size_allocated;
    s.heapAllocated = stats.size_in_use;
    return s;
}

std::string describe(const Snapshot& s) {
    return std::format("footprint {:.1f} MB, internal {:.1f} MB, rss {:.1f} MB | heap {:.1f}/{:.1f} MB",
                       mb(s.privateCommit), mb(s.privateWorkingSet), mb(s.workingSet),
                       mb(s.heapAllocated), mb(s.heapCommitted));
}

std::string detailedReport() {
    const Snapshot s = take();
    return describe(s) + "\n";
}

} // namespace st::mem
