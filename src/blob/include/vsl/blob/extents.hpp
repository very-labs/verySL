#pragma once
#include <vsl/blob/blob.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace vsl::blob {
struct Extent {
    Reader source;
    std::uint64_t offset, length;
};
namespace detail {
class Directory final : public Source {
    using U = std::uint64_t;
    std::vector<Extent> extents_;
    std::vector<U> ends_;
    std::size_t locate(U pos) const {
        return std::upper_bound(ends_.begin(),ends_.end(),pos) - ends_.begin();
    }
public:
    struct Edit {
        std::weak_ptr<const void> origin;
        BlobRef before;
        U prefix, suffix;
    };
    std::optional<Edit> edit;
    static const Directory* get(const Reader& r) { return dynamic_cast<const Directory*>(r.source_.get()); }
    static void retain(std::vector<Extent>& parts,const Reader& old,U pos,U n) {
        check(old.size(),pos,n);
        if (!n) return;
        auto d = get(old);
        if (!d) { parts.push_back({old,pos,n}); return; }
        for (auto i=d->locate(pos); n; ++i) {
            const auto& p = d->extents_.at(i);
            auto available = d->ends_[i]-pos;
            U take = std::min(n,available);
            parts.push_back({p.source,p.offset+(p.length-available),take});
            pos += take;
            n -= take;
        }
    }
    static Reader replace(const Reader& old, U offset, U remove, std::string text,
                          std::weak_ptr<const void> origin) {
        check(old.size(),offset,remove);
        if (text.size() > UINT64_MAX-(old.size()-remove)) throw std::length_error("range overflow");
        U suffix = old.size()-offset-remove;
        std::vector<Extent> parts;
        retain(parts,old,0,offset);
        U size = offset+text.size()+suffix;
        if (!text.empty()) {
            auto insert = Reader::memory(std::move(text));
            parts.push_back({insert,0,insert.size()});
        }
        retain(parts,old,offset+remove,suffix);
        U digest = seed;
        Reader deepest;
        for (const auto& p : parts) {
            if (p.source.nesting_ >= deepest.nesting_) deepest = p.source;
            p.source.chunks(p.offset,p.length,65536,[&](ByteView v) { digest=hash(v.bytes(),digest); });
        }
        auto dir = std::make_shared<Directory>(std::move(parts),size);
        if (deepest.nesting_>=60 || dir->extents_.size()>4096)
            return Reader::memory(Reader({0,0,size,digest},dir).materialize());
        dir->edit = Edit{std::move(origin),old.ref(),offset,suffix};
        return {{0,0,size,digest},std::move(dir),deepest};
    }
    Directory(std::vector<Extent> parts, U size) : extents_(std::move(parts)) {
        U total = 0;
        for (const auto& p : extents_) {
            check(p.source.size(),p.offset,p.length);
            if (!p.length || p.length > size-total) throw std::invalid_argument("invalid extent");
            total += p.length;
            ends_.push_back(total);
        }
        if (total != size) throw std::invalid_argument("incomplete extent directory");
    }
    void read_at(U pos, std::span<std::uint8_t> out) const override {
        for (auto i = locate(pos); !out.empty(); ++i) {
            const auto& p = extents_.at(i);
            auto n = static_cast<std::size_t>(std::min<U>(ends_[i]-pos,out.size()));
            p.source.read_at(p.offset + (p.length-(ends_[i]-pos)),out.first(n));
            pos += n;
            out = out.subspan(n);
        }
    }
    std::optional<ByteView> try_view(U pos, std::size_t n) const override {
        if (!n) return ByteView{};
        auto i = locate(pos);
        const auto& p = extents_.at(i);
        if (n > ends_[i]-pos) return {};
        return p.source.try_view(p.offset + (p.length-(ends_[i]-pos)),n);
    }
};
}
// The directory validates ranges. The caller supplies a trusted aggregate digest or verifies it before publication.
inline Reader from_extents(BlobRef ref, std::vector<Extent> parts) {
    if (!ref.size && ref.hash!=seed) throw std::invalid_argument("invalid empty digest");
    Reader deepest;
    for (auto& p : parts) {
        if (!p.source.source_) throw std::invalid_argument("missing extent source");
        if (p.source.nesting_ >= deepest.nesting_) deepest = p.source;
    }
    return {ref,std::make_shared<detail::Directory>(std::move(parts),ref.size),deepest};
}
struct SpliceRange {
    std::uint64_t prefix = 0, suffix = 0;
    std::uint64_t changed(std::uint64_t size) const {
        detail::check(size,prefix,suffix);
        return size-prefix-suffix;
    }
};
inline SpliceRange difference(std::span<const Extent> parts, const Reader& after) {
    using U = std::uint64_t;
    constexpr U block = 65536;
    SpliceRange range;
    U left = 0;
    for (const auto& p : parts) {
        detail::check(p.source.size(),p.offset,p.length);
        if (p.length > UINT64_MAX-left) throw std::length_error("directory overflow");
        left += p.length;
    }
    left = std::min(left,after.size());
    for (bool reverse : {false,true}) {
        auto& count = reverse ? range.suffix : range.prefix;
        bool mismatch = false;
        for (std::size_t i=0; i<parts.size() && left && !mismatch; ++i) {
            const auto& p = parts[reverse ? parts.size()-1-i : i];
            U pos = reverse ? p.offset+p.length : p.offset;
            for (U remaining=p.length; remaining && left;) {
                U room = reverse ? (pos-1)%block+1 : block-pos%block;
                auto n = static_cast<std::size_t>(std::min({room,left,remaining}));
                auto a = p.source.read(reverse ? pos-n : pos,n);
                auto b = after.read(reverse ? after.size()-count-n : count,n);
                auto equal = reverse ? std::mismatch(a.rbegin(),a.rend(),b.rbegin()).first-a.rbegin()
                                     : std::mismatch(a.begin(),a.end(),b.begin()).first-a.begin();
                count += equal;
                left -= equal;
                if (static_cast<std::size_t>(equal) < n) { mismatch = true; break; }
                remaining -= n;
                pos = reverse ? pos-n : pos+n;
            }
        }
    }
    return range;
}
}
