// macOS graphics device lifecycle: CoreGraphics / Metal draw without a swap-chain loss model;
// releaseHooks still drop cached bitmaps, icon masks, and blurred backdrops on idle release.
#include "gfx/Device.h"

#include "core/Log.h"

#include <malloc/malloc.h>

namespace st::gfx {

Device& Device::get() {
    static Device instance;
    return instance;
}

void Device::init() {}

void Device::release() {
    for (size_t i = 0; i < releaseHooks_.size(); ++i) releaseHooks_[i].second();
    trim();
    ST_LOG_INFO("gfx", "baked pictures released (idle)");
}

void Device::trim() { malloc_zone_pressure_relief(nullptr, 0); }

int Device::addReleaseHook(std::function<void()> hook) {
    releaseHooks_.emplace_back(++nextHook_, std::move(hook));
    return nextHook_;
}

void Device::removeReleaseHook(int token) {
    std::erase_if(releaseHooks_, [token](const auto& h) { return h.first == token; });
}

void Device::shutdown() { releaseHooks_.clear(); }

} // namespace st::gfx
