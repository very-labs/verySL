#pragma once
#include <vsl/blob/batch.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vsl::blob {
namespace detail {
inline constexpr auto gear=[] {
    std::array<std::uint64_t,256> table{};
    std::uint64_t n=0x9e3779b97f4a7c15ULL;
    for (auto& value:table) {
        n^=n>>12; n^=n<<25; n^=n>>27;
        value=n*2685821657736338717ULL;
    }
    return table;
}();
}
template<class F> void scan_chunks(const Reader& r,bool content_defined,F visit) {
    std::uint64_t pos=0,start=0,rolling=0,digest=seed;
    while (pos<r.size()) {
        std::vector<ReadRange> ranges;
        for (auto i=pos;i<r.size() && ranges.size()<16;) {
            auto n=static_cast<std::size_t>(std::min<std::uint64_t>(65536,r.size()-i));
            ranges.push_back({i,n});
            i+=n;
        }
        auto batch=prefetch(r,ranges,1<<20);
        for (auto& view:batch.views) {
            if (!content_defined) {
                visit(pos,view.size(),hash(view.bytes()));
                pos+=view.size();
                continue;
            }
            for (auto b:view.bytes()) {
                rolling=(rolling<<1)+detail::gear[b];
                digest=(digest^b)*1099511628211ULL;
                auto n=++pos-start;
                if (n==65536 || (n>=16384 && !(rolling&16383)) || pos==r.size()) {
                    visit(start,static_cast<std::size_t>(n),digest);
                    start=pos;
                    rolling=0;
                    digest=seed;
                }
            }
        }
    }
}
}
