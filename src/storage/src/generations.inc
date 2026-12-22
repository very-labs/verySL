void Journal::start_checkpoint(size_t chunk_bytes) {
    require(!p_->pending, "checkpoint already pending");
    require(chunk_bytes > live::CheckpointWriter::overhead, "checkpoint budget too small");
    Impl::Generation g{begin_checkpoint(),chunk_bytes,p_->state};
    auto& h = g.frozen;
    require(g.writer.target() == h.tip.ack, "checkpoint target changed");
    h.checkpoint = h.tip;
    h.checkpoint_slot ^= 1;
    h.chunks = h.checkpoint_bytes = 0;
    h.checkpoint_hash = g.checksum = p_->identity;
    p_->db->transaction([&](Transaction& tx) {
        p_->guard(tx);
        if (auto prior = tx.get("staging")) {
            Reader r(*prior);
            require(r.get() == p_->identity, "invalid checkpoint staging identity");
            g.lease = r.get();
            g.extent = r.get();
            r.finish();
        }
        require(g.lease != UINT64_MAX, "checkpoint lease exhausted");
        tx.put("staging",p_->staging(++g.lease,g.extent));
    });
    p_->pending.emplace(std::move(g));
    try {
        auto& pending = *p_->pending;
        p_->externalize(pending.writer,pending.refs);
    } catch (...) {
        cancel_checkpoint();
        throw;
    }
}

std::vector<blob::BlobRef> Journal::checkpoint_blobs() const {
    require(!checkpoint_pending(), "checkpoint still staging");
    p_->db->read_transaction([&](Transaction& tx) { p_->guard(tx); });
    std::vector<blob::BlobRef> refs;
    refs.reserve(p_->references.segments.size());
    for (const auto& entry : p_->references.segments) refs.push_back(entry.second);
    return refs;
}

bool Journal::checkpoint_pending() const noexcept { return p_->pending.has_value(); }
void Journal::cancel_checkpoint() noexcept { p_->pending.reset(); }

bool Journal::step_checkpoint(size_t max_chunks) {
    require(checkpoint_pending() && max_chunks, "missing checkpoint or empty batch");
    auto& g = *p_->pending;
    auto& h = g.frozen;
    auto prefix = Impl::chunk_prefix(h);
    try {
        if (!g.writer.done() || g.extent > h.chunks) {
            std::vector<Packet> batch;
            while (!g.writer.done() && batch.size() < max_chunks) {
                auto part = g.writer.next(g.chunk_bytes);
                require(part.size() <= UINT64_MAX-h.checkpoint_bytes, "checkpoint size overflow");
                h.checkpoint_hash = digest(part,h.checkpoint_hash);
                h.checkpoint_bytes += part.size();
                batch.push_back(std::move(part));
            }
            p_->db->transaction([&](Transaction& tx) {
                p_->guard_stage(tx,g);
                for (auto& part : batch) {
                    tx.put(key(prefix,h.chunks++),part);
                    p_->db->signal(FaultPoint::CheckpointChunk);
                }
                g.extent = std::max(g.extent,h.chunks);
                auto remaining = max_chunks - batch.size();
                while (g.writer.done() && g.extent > h.chunks && remaining) {
                    tx.erase(key(prefix,--g.extent));
                    --remaining;
                }
                tx.put("staging",p_->staging(g.lease,g.extent));
            });
            return false;
        }
        if (g.verified < h.chunks) {
            p_->db->read_transaction([&](Transaction& tx) {
                p_->guard_stage(tx,g);
                for (size_t n = 0; n < max_chunks && g.verified < h.chunks; ++n)
                    g.checksum = digest(load(tx,key(prefix,g.verified++)),g.checksum);
                if (g.verified == h.chunks)
                    require(g.checksum == h.checkpoint_hash && tx.count(prefix) == h.chunks,
                            "staged checkpoint mismatch");
            });
            return false;
        }
        // Preserve all publications and retention changes made after the freeze.
        p_->validate(g.refs,p_->options.verify_blobs);
        auto next = p_->state;
        require(next.checkpoint_slot != h.checkpoint_slot && next.checkpoint.seq <= h.checkpoint.seq &&
                h.checkpoint.seq <= next.tip.seq, "obsolete checkpoint");
        next.checkpoint = h.checkpoint;
        next.chunks = h.chunks;
        next.checkpoint_bytes = h.checkpoint_bytes;
        next.checkpoint_hash = h.checkpoint_hash;
        next.checkpoint_slot = h.checkpoint_slot;
        p_->db->transaction([&](Transaction& tx) {
            p_->guard_stage(tx,g);
            p_->manifest(tx,next);
            tx.put("staging",p_->staging(g.lease,p_->state.chunks));
            p_->save(tx,next);
        });
        p_->state = next;
        p_->references = std::move(g.refs);
        cancel_checkpoint();
        return true;
    } catch (...) {
        cancel_checkpoint();
        throw;
    }
}

void Journal::checkpoint(size_t size) {
    start_checkpoint(size);
    while (!step_checkpoint()) {}
}
