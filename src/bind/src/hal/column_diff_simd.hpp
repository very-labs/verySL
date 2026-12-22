#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vsl::bind::hal {

void diff_u8_exact(const void* cur,
                   void* shadow,
                   std::size_t count,
                   std::vector<std::uint32_t>& out_rows);

void diff_u32_exact(const void* cur,
                    void* shadow,
                    std::size_t count,
                    std::vector<std::uint32_t>& out_rows);

void diff_u64_exact(const void* cur,
                    void* shadow,
                    std::size_t count,
                    std::vector<std::uint32_t>& out_rows);

void diff_f32_epsilon(const void* cur,
                      void* shadow,
                      std::size_t count,
                      float eps,
                      std::vector<std::uint32_t>& out_rows);

void diff_f64_epsilon(const void* cur,
                      void* shadow,
                      std::size_t count,
                      double eps,
                      std::vector<std::uint32_t>& out_rows);

}  // namespace vsl::bind::hal
