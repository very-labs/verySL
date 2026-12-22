    using Owner = std::weak_ptr<const void>;
    using FieldKey = std::pair<u64,u32>;
    struct FieldSnapshot {
        Owner origin;
        blob::BlobRef ref;
    };
    struct References {
        std::map<u64,blob::BlobRef> segments;
        std::map<FieldKey,FieldSnapshot> fields;
    };
    References references;
#ifdef VSL_STORAGE_BLOBS
    using Parts = std::vector<blob::Extent>;
    static constexpr size_t max_parts = 256;
    static constexpr u64 directory_version = 2;
    static constexpr u64 packed = u64{1}<<63;
    blob::Reader open_blob(blob::BlobRef ref, bool strict, bool lazy = false) const {
        auto source = lazy ? options.blobs->open_lazy(ref) : options.blobs->open(ref);
        require(source.ref() == ref && (!strict || source.verify()), "invalid external checkpoint text");
        return source;
    }
    Parts directory(blob::BlobRef ref, References& refs) const {
        require(ref.size <= options.blobs->max_bytes(),"text exceeds store limit");
        if (ref.revision == 1) {
            refs.segments.emplace(ref.id,ref);
            return {{open_blob(ref,false,true),0,ref.size}};
        }
        if (ref.revision & packed) {
            auto it=refs.segments.find(ref.id);
            auto physical = it==refs.segments.end() ? options.blobs->describe(ref.id) : it->second;
            refs.segments.emplace(physical.id,physical);
            return {{open_blob(physical,false,true),ref.revision^packed,ref.size}};
        }
        require(ref.revision == directory_version,"unknown text directory");
        auto meta = options.blobs->describe(ref.id);
        require(meta.size <= 32+48*max_parts,"text directory too large");
        auto bytes = open_blob(meta,false).materialize();
        Reader input(blob::bytes(bytes));
        require(input.get()==0x31445356 && input.get()==ref.size && input.get()==ref.hash,
                "wrong text directory");
        refs.segments.emplace(meta.id,meta);
        Parts parts;
        while (!input.rest.empty()) {
            blob::BlobRef part{input.get(),input.get(),input.get(),input.get()};
            auto offset = input.get(), n = input.get();
            require(part.id != meta.id && part.revision == 1,"nested text directory");
            parts.push_back({open_blob(part,false,true),offset,n});
            refs.segments.emplace(part.id,part);
        }
        return parts;
    }
    blob::Reader load_field(blob::BlobRef ref, References& refs) const {
        auto parts = directory(ref,refs);
        if (ref.revision == 1) return parts.front().source;
        return blob::from_extents(ref,std::move(parts));
    }
    void validate(const References& refs, bool strict) const {
        for (const auto& entry : refs.segments) open_blob(entry.second,strict);
        for (const auto& [key,field] : refs.fields) if (field.ref.revision != 1) {
            References actual;
            auto reader = load_field(field.ref,actual);
            for (auto& [id,part] : actual.segments) {
                auto it = refs.segments.find(id);
                require(it != refs.segments.end() && it->second == part,"missing directory dependency");
            }
            require(!strict || reader.verify(),"invalid aggregate text");
        }
    }
    void resolve(live::CheckpointReader& reader) {
        if (!options.blobs) return;
        reader.resolve_fields([this](blob::BlobRef ref,u64 id,u32 key) {
            auto source = load_field(ref,references);
            require(!options.verify_blobs || source.verify(),"invalid external text");
            references.fields[{id,key}] = {source.owner(),ref};
            return source;
        });
    }
    blob::Reader write_part(const blob::Reader& source,u64 offset,u64 count,u64* digest=nullptr) const {
        auto out = options.blobs->begin();
        source.chunks(offset,count,65536,[&](blob::ByteView chunk) {
            out->append(chunk.bytes());
            if (digest) *digest = blob::hash(chunk.bytes(),*digest);
        });
        return out->finish();
    }
    static void retain(const Parts& parts,u64 offset,u64 length,Parts& result) {
        for (const auto& part : parts) {
            if (!length) break;
            if (offset >= part.length) { offset -= part.length; continue; }
            auto n = std::min(length,part.length-offset);
            result.push_back({part.source,part.offset+offset,n});
            length -= n;
            offset = 0;
        }
        require(!length,"invalid retained range");
    }
    static bool efficient(const Parts& parts,u64 size,u64 added) {
        std::map<u64,u64> unique;
        u64 budget = size > UINT64_MAX/2 ? UINT64_MAX : size*2;
        budget -= added;
        for (const auto& part : parts) {
            auto ref = part.source.ref();
            if (!unique.emplace(ref.id,ref.size).second) continue;
            if (ref.size > budget) return false;
            budget -= ref.size;
        }
        return true;
    }
    blob::BlobRef persist_field(const blob::Reader& source,Owner owner,FieldKey key,References& refs) const {
        require(source.size() <= options.blobs->max_bytes(),"text exceeds store limit");
        auto it = references.fields.find(key);
        if (it != references.fields.end()) {
            auto& old = it->second;
            bool same = !owner.expired() && !owner.owner_before(old.origin) && !old.origin.owner_before(owner);
            if (same && old.ref.size == source.size() && old.ref.hash == source.ref().hash) {
                load_field(old.ref,refs);
                return old.ref;
            }
            if (options.incremental_blobs && old.ref.size/2 <= source.size()) {
                References scratch;
                Parts parts;
                blob::SpliceRange range;
                try {
                    parts = directory(old.ref,scratch);
                    auto dir = blob::detail::Directory::get(source);
                    if (same && source.size()>old.ref.size) range = {old.ref.size,0};
                    else if (dir && dir->edit && dir->edit->before.size==old.ref.size &&
                             dir->edit->before.hash==old.ref.hash && !dir->edit->origin.owner_before(old.origin) &&
                             !old.origin.owner_before(dir->edit->origin))
                        range = {dir->edit->prefix,dir->edit->suffix};
                    else range = blob::difference(parts,source);
                } catch (const std::runtime_error&) {
                    // A complete replacement may still be readable without the old files.
                    if (same) throw;
                    range = {};
                }
                auto n = range.changed(source.size());
                Parts next, tail;
                retain(parts,0,range.prefix,next);
                retain(parts,old.ref.size-range.suffix,range.suffix,tail);
                if (n < source.size() && next.size()+tail.size()+(n!=0) <= max_parts &&
                    efficient(parts,source.size(),n)) {
                    u64 digest = old.ref.hash;
                    if (n) next.push_back({write_part(source,range.prefix,n,same ? &digest : nullptr),0,n});
                    require(!same || digest==source.ref().hash,"invalid appended text");
                    next.insert(next.end(),tail.begin(),tail.end());
                    return write_directory(source,next,refs);
                }
            }
        }
        auto ref = write_part(source,0,source.size()).ref();
        require(ref.hash == source.ref().hash && ref.size == source.size(),"external text changed during write");
        refs.segments.emplace(ref.id,ref);
        return ref;
    }
    blob::BlobRef write_directory(const blob::Reader& source,const Parts& parts,References& refs) const {
        Writer record;
        record.put(0x31445356); record.put(source.size()); record.put(source.ref().hash);
        for (const auto& part : parts) {
            auto r = part.source.ref();
            for (auto v : {r.id,r.revision,r.size,r.hash,part.offset,part.length}) record.put(v);
            refs.segments.emplace(r.id,r);
        }
        auto out = options.blobs->begin();
        out->append(record.seal());
        auto meta = out->finish().ref();
        refs.segments.emplace(meta.id,meta);
        return {meta.id,directory_version,source.size(),source.ref().hash};
    }
    void deduplicate(live::CheckpointWriter& writer,References& refs) const {
        using Chunk = std::pair<u64,u64>;
        std::map<Chunk,blob::Extent> index;
        constexpr size_t capacity=65536;
        bool seeded=false;
        writer.visit_fields(options.blob_threshold,[&](const blob::Reader& source,Owner owner,u64 id,u32 field) {
            if (references.fields.contains({id,field}) || source.size()>max_parts*65536) return;
            if (!seeded) {
                seeded=true;
                size_t remaining=capacity;
                for (auto& [key,old]:references.fields) {
                    if (!remaining) break;
                    if (old.ref.revision!=directory_version) continue;
                    References scratch;
                    for (auto& e:directory(old.ref,scratch)) {
                        if (!remaining) break;
                        if (!e.length || e.length>65536) continue;
                        --remaining;
                        auto data=e.source.read(e.offset,static_cast<size_t>(e.length));
                        index.try_emplace({e.length,blob::hash(blob::bytes(data))},e);
                    }
                }
            }
            require(source.size()<=options.blobs->max_bytes(),"text exceeds store limit");
            struct Slice { u64 offset,length,hash; };
            std::vector<Slice> slices;
            blob::scan_chunks(source,true,[&](u64 pos,size_t n,u64 hash){slices.push_back({pos,n,hash});});
            if (slices.size()>max_parts || 32+48*slices.size()>options.blobs->max_bytes()) return;
            Parts parts;
            std::map<Chunk,size_t> pending;
            std::string bytes;
            u64 digest=blob::seed;
            for (auto [pos,n,hash]:slices) {
                auto chunk=source.read(pos,static_cast<size_t>(n));
                digest=blob::hash(blob::bytes(chunk),digest);
                Chunk key{n,hash};
                if (auto it=index.find(key);it!=index.end()) {
                    auto& e=it->second;
                    if (e.source.read(e.offset,chunk.size())==chunk) {
                        parts.push_back(e);
                        continue;
                    }
                }
                auto [it,added]=pending.emplace(key,bytes.size());
                auto offset=it->second;
                if (added || bytes.compare(offset,chunk.size(),chunk)!=0) {
                    offset=bytes.size();
                    bytes.append(chunk);
                }
                parts.push_back({{},offset,n});
            }
            require(digest==source.ref().hash,"invalid chunked source");
            if (!bytes.empty()) {
                auto out=options.blobs->begin();
                out->append(blob::bytes(bytes));
                auto data=open_blob(out->finish().ref(),false,true);
                for (auto& e:parts) if (!e.source.size()) e.source=data;
                for (auto [key,offset]:pending) {
                    if (index.size()>=capacity) break;
                    index.try_emplace(key,blob::Extent{data,offset,key.first});
                }
            }
            refs.fields[{id,field}]={owner,write_directory(source,parts,refs)};
        });
    }
    void pack_fields(live::CheckpointWriter& writer,References& refs) const {
        const auto limit = std::min({options.pack_bytes,options.blobs->max_bytes(),packed-1});
        std::unique_ptr<blob::Writer> out;
        std::vector<FieldKey> pending;
        auto flush = [&] {
            if (!out) return;
            auto physical = out->finish().ref();
            refs.segments.emplace(physical.id,physical);
            for (auto key : pending) refs.fields.at(key).ref.id = physical.id;
            pending.clear();
            out.reset();
        };
        writer.visit_fields(options.blob_threshold,[&](const blob::Reader& source,Owner owner,u64 id,u32 field) {
            FieldKey key{id,field};
            if (source.size()>limit || refs.fields.contains(key)) return;
            if (auto it=references.fields.find(key);it!=references.fields.end()) {
                const auto& old=it->second;
                if (options.incremental_blobs || (!owner.owner_before(old.origin) && !old.origin.owner_before(owner)
                    && source.size()==old.ref.size && source.ref().hash==old.ref.hash)) return;
            }
            if (out && source.size()>limit-out->size()) flush();
            if (!out) out = options.blobs->begin();
            auto offset = out->size();
            u64 hash = blob::seed;
            source.chunks(0,source.size(),65536,[&](blob::ByteView v) {
                hash = blob::hash(v.bytes(),hash);
                out->append(v.bytes());
            });
            require(hash==source.ref().hash,"invalid pack entry");
            refs.fields[key] = {owner,{0,packed|offset,source.size(),hash}};
            pending.push_back(key);
        });
        flush();
    }
    void externalize(live::CheckpointWriter& writer, References& refs) const {
        if (!options.blobs) return;
        if (options.deduplicate_blobs) deduplicate(writer,refs);
        if (options.pack_bytes) pack_fields(writer,refs);
        writer.externalize_fields(options.blob_threshold,[this,&refs](const blob::Reader& source,
                                                                      Owner owner,u64 id,u32 key) {
            if (auto it=refs.fields.find({id,key});it!=refs.fields.end()) return it->second.ref;
            auto ref = persist_field(source,owner,{id,key},refs);
            refs.fields[{id,key}] = {owner,ref};
            return ref;
        });
    }
#else
    void validate(const References&, bool) const {}
    void resolve(live::CheckpointReader&) {}
    void externalize(live::CheckpointWriter&, References&) const {}
#endif
