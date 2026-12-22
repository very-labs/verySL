    static std::string_view chunk_prefix(const Head& h) {
        return h.checkpoint_slot ? "checkpoint_alt/" : "checkpoint/";
    }
    struct Generation {
        live::CheckpointWriter writer;
        size_t chunk_bytes;
        Head frozen;
        u64 lease = 0, extent = 0, verified = 0, checksum = 0;
        References refs{};
    };
    std::optional<Generation> pending;

    // A lease distinguishes two builders that froze the same committed head.
    Packet staging(u64 lease, u64 extent) const {
        Writer w;
        w.put(identity); w.put(lease); w.put(extent);
        return w.seal();
    }
    void guard_stage(Transaction& tx, const Generation& g) const {
        guard(tx);
        require(load(tx,"staging") == staging(g.lease,g.extent), "checkpoint superseded");
    }
    void manifest(Transaction& tx, const Head& h) const {
        Writer w;
        w.put(identity); h.checkpoint.write(w); w.put(h.chunks); w.put(h.checkpoint_bytes);
        tx.put("manifest",w.seal());
    }
    void snapshot(Transaction& tx, Head& h, live::CheckpointWriter writer, size_t size, References& refs) const {
        require(writer.target() == h.tip.ack, "checkpoint target changed");
        externalize(writer,refs);
        auto old = h.chunks;
        h.chunks = h.checkpoint_bytes = 0;
        h.checkpoint_hash = identity;
        while (!writer.done()) {
            auto part = writer.next(size);
            h.checkpoint_hash = digest(part,h.checkpoint_hash);
            tx.put(key(chunk_prefix(h),h.chunks++),part);
            h.checkpoint_bytes += part.size();
            db->signal(FaultPoint::CheckpointChunk);
        }
        for (u64 i = h.chunks; i < old; ++i) tx.erase(key(chunk_prefix(h),i));
        validate(refs,options.verify_blobs);
        h.checkpoint = h.tip;
        manifest(tx,h);
    }
    void verify_checkpoint(Transaction& tx, live::CheckpointReader* reader = nullptr) const {
        auto bytes = load(tx,"manifest");
        Reader m(bytes);
        require(m.get() == identity && Point::read(m) == state.checkpoint && m.get() == state.chunks &&
                m.get() == state.checkpoint_bytes, "invalid checkpoint manifest");
        m.finish();
        u64 total = 0, checksum = identity;
        for (u64 i = 0; i < state.chunks; ++i) {
            auto part = load(tx,key(chunk_prefix(state),i));
            if (reader) require(reader->append(part).delivery == Delivery::Applied, "invalid checkpoint chunk");
            checksum = digest(part,checksum);
            total += part.size();
        }
        require(total == state.checkpoint_bytes && checksum == state.checkpoint_hash, "checkpoint checksum mismatch");
    }
