#pragma once

#include "vsl/live/sync_policy.hpp"
#include "vsl/window/window.hpp"

namespace vsl::window {

inline constexpr live::StateWatermark watermark_of(const Subscription& sub) noexcept {
    return {sub.identity.epoch, sub.revision};
}

inline constexpr live::StateWatermark watermark_of(const Page& page) noexcept {
    return {page.identity.epoch, page.revision};
}

inline constexpr live::StateWatermark watermark_of(const Cursor& cursor) noexcept {
    return {cursor.identity.epoch, cursor.revision};
}

inline constexpr live::WatermarkStatus check_watermark(const Subscription& current,
                                                       live::StateWatermark target) noexcept {
    return target.check(watermark_of(current));
}

inline constexpr live::WatermarkStatus check_watermark(const Page& current,
                                                       live::StateWatermark target) noexcept {
    return target.check(watermark_of(current));
}

}  // namespace vsl::window
