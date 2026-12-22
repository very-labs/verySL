#pragma once
#include <vsl/blob/blob.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <span>
#include <stdexcept>
#include <vector>

namespace vsl::blob {
struct ReadRange {
    std::uint64_t offset;
    std::size_t count;
    unsigned priority = 0;
};
struct ReadBatch {
    std::vector<ByteView> views;
    std::size_t reads = 0, bytes = 0;
};
// Submit on an IO worker to prefetch. Views share each merged immutable read.
inline ReadBatch prefetch(const Reader& source,std::span<const ReadRange> requests,
                          std::size_t budget,std::size_t gap=0) {
    struct Group { std::uint64_t start,end; std::size_t first,last; unsigned priority; };
    std::vector<std::size_t> order(requests.size());
    std::iota(order.begin(),order.end(),std::size_t{});
    for (auto r : requests) detail::check(source.size(),r.offset,r.count);
    std::sort(order.begin(),order.end(),[&](auto a,auto b){return requests[a].offset<requests[b].offset;});
    std::vector<Group> groups;
    for (std::size_t i=0;i<order.size();++i) {
        auto r=requests[order[i]];
        if (!r.count) continue;
        if (groups.empty() || (r.offset>groups.back().end && r.offset-groups.back().end>gap))
            groups.push_back({r.offset,r.offset+r.count,i,i+1,r.priority});
        else {
            auto& g=groups.back();
            g.end=std::max(g.end,r.offset+r.count);
            g.last=i+1;
            g.priority=std::max(g.priority,r.priority);
        }
    }
    ReadBatch result;
    for (auto g:groups) {
        if (g.end-g.start>budget-result.bytes) throw std::length_error("prefetch budget");
        result.bytes+=static_cast<std::size_t>(g.end-g.start);
    }
    std::stable_sort(groups.begin(),groups.end(),[](auto a,auto b){return a.priority>b.priority;});
    result.views.resize(order.size());
    for (auto g:groups) {
        auto n=static_cast<std::size_t>(g.end-g.start);
        auto view=source.try_view(g.start,n);
        if (!view) {
            auto data=std::make_shared<std::vector<std::uint8_t>>(n);
            source.read_at(g.start,*data);
            view.emplace(data,Bytes(*data));
        }
        ++result.reads;
        for (auto i=g.first;i<g.last;++i) {
            auto r=requests[order[i]];
            if (r.count) result.views[order[i]]=view->slice(static_cast<std::size_t>(r.offset-g.start),r.count);
        }
    }
    return result;
}
}
