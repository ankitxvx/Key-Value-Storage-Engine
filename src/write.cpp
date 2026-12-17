#include "detail/engine.hpp"
#include <algorithm>
#include <limits>

namespace kv {

bool Store::Impl::submit(const std::vector<Mutation>& mutations, std::optional<std::uint64_t> expected) {
    if (mutations.empty()) {
        if (!expected) return true;
        std::lock_guard<std::mutex> guard(mutex);
        healthy();
        return *expected == sequence;
    }
    std::size_t total = mutations.size() == 1 ? 0 : 17;
    for (const auto& m : mutations) {
        if (m.type != Mutation::Type::Put && m.type != Mutation::Type::Erase)
            throw std::invalid_argument("Invalid mutation type");
        if (m.type == Mutation::Type::Erase && !m.value.empty()) throw std::invalid_argument("Erase has a value");
        if (m.key.size() > max_record - 17 || m.value.size() > max_record - 17 - m.key.size())
            throw std::length_error("Record exceeds 64 MiB");
        const auto size = 25 + m.key.size() + m.value.size();
        if (mutations.size() > 1 && size > max_record - total) throw std::length_error("Batch exceeds 64 MiB");
        total += size;
    }
    const auto start = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> guard(mutex);
    healthy();
    Request request{mutations, expected, false, false, {}};
    writers.push_back(&request);
    cv.wait(guard, [&] { return request.done || (!writer_active && (error || writers.front() == &request)); });
    if (!request.done && !error) {
        writer_active = true;
        if (options.group_commit_delay_us)
            cv.wait_for(guard, std::chrono::microseconds(options.group_commit_delay_us), [&] { return error || writers.size() >= 64; });
        const auto count = std::min<std::size_t>(64, writers.size());
        try {
            healthy();
            // Apply backpressure while a slow flush owns the immutable table.
            cv.wait(guard, [&] { return error || !immutable || memory_bytes < options.memtable_bytes; });
            healthy();
            std::vector<std::vector<Record>> groups;
            auto next = sequence;
            for (std::size_t i = 0; i < count; ++i) {
                auto& queued = *writers[i];
                if (queued.expected && *queued.expected != next) continue;
                groups.emplace_back();
                for (const auto& m : queued.mutations) {
                    if (next == std::numeric_limits<std::uint64_t>::max()) fail("Sequence exhausted");
                    groups.back().push_back({++next, m.type == Mutation::Type::Erase, m.key, m.value});
                }
                const auto frame = encode_batch(groups.back());
                inject(options.fault_injector, "wal.write");
                wal->write(frame);
                counters.wal_bytes_written += frame.size();
                inject(options.fault_injector, "wal.after_write");
                queued.accepted = true;
            }
            if (!groups.empty()) {
                inject(options.fault_injector, "wal.sync");
                wal->sync();
                inject(options.fault_injector, "wal.after_sync");
                ++counters.wal_syncs;
                if (groups.size() > 1) counters.grouped_requests += groups.size();
                for (const auto& group : groups) for (const auto& r : group) add(r);
                counters.writes += next - sequence;
                sequence = next;
                counters.batches += groups.size();
            }
        } catch (...) { error = std::current_exception(); }
        for (std::size_t i = 0; i < count; ++i) {
            writers.front()->error = error;
            writers.front()->done = true;
            writers.pop_front();
        }
        writer_active = false;
        cv.notify_all();
    }
    // A background failure can wake queued writers that were not in a group.
    if (!request.done) {
        writers.erase(std::find(writers.begin(), writers.end(), &request));
        request.error = error;
        cv.notify_all();
    }
    if (request.error) std::rethrow_exception(request.error);
    if (request.accepted) counters.write_latency_ns += elapsed_ns(start);
    return request.accepted;
}

void Store::Impl::checkpoint_wal() {
    // Atomic replacement preserves all committed active versions. Their old
    // batch envelopes can be flattened because the whole replacement is synced.
    std::vector<const Record*> records;
    for (const auto& pair : memtable) for (const auto& r : pair.second) records.push_back(&r);
    std::sort(records.begin(), records.end(), [](auto a, auto b) { return a->sequence < b->sequence; });
    {
        File output(directory / "WAL.tmp", "wb");
        inject(options.fault_injector, "wal.checkpoint");
        for (const auto* r : records) output.write(encode(*r));
        output.sync();
    }
    wal.reset();
    publish(directory / "WAL.tmp", directory / "WAL");
    wal = std::make_unique<File>(directory / "WAL", "r+b");
    wal->seek(fs::file_size(directory / "WAL"));
}

} // namespace kv
