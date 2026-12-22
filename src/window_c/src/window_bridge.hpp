#pragma once
#include <vsl/vsl_window_c.h>
#include <vsl/window/window.hpp>
#include "bridge.hpp"

struct VslTimeline { vsl::window::Timeline value; };
struct VslWindowPage { vsl::window::Page value; };

namespace vsl::window_c {
inline window::Identity identity(VslWindowIdentity x) { return {x.collection,x.epoch,x.ordering,x.scope,x.baseline}; }
inline VslWindowIdentity identity(window::Identity x) { return {x.collection,x.epoch,x.ordering,x.scope,x.baseline}; }

template<class Handle, class F>
VslLiveStatus output(Handle** out, F make) noexcept {
    return live_c::guard([&] {
        live_c::require(out != nullptr);
        *out = nullptr;
        *out = new Handle{make()};
    });
}
}
