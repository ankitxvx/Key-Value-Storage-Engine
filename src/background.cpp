#include "detail/engine.hpp"
#include <algorithm>

namespace kv {

void Store::Impl::work() noexcept {
    std::unique_lock<std::mutex> guard(mutex);
    bool flushed = false;
    try {
        while (true) {
            cv.wait(guard, [&] { return stopping || error || immutable ||
                (!memtable.empty() && (memory_bytes >= options.memtable_bytes || flush_target > checkpoint)) ||
                compact_requested > compact_completed ||
                (options.compaction_table_trigger && tables.size() >= options.compaction_table_trigger); });
            if (stopping || error) return;
            const bool merge_due = compact_requested > compact_completed ||
                (options.compaction_table_trigger && tables.size() >= options.compaction_table_trigger);
            if ((!merge_due || !flushed) && !immutable && !memtable.empty() &&
                (memory_bytes >= options.memtable_bytes || flush_target > checkpoint)) {
                immutable = std::make_shared<MemTable>(std::move(memtable));
                memtable.clear();
                immutable_bytes = memory_bytes; memory_bytes = 0;
                immutable_sequence = sequence;
            }
            if (immutable) {
                const auto data = immutable;
                const auto target = immutable_sequence;
                const auto path = allocate_table();
                guard.unlock();
                auto table = write_table(path, *data, options);
                guard.lock();
                healthy();
                auto updated = tables;
                updated.push_back(std::move(table));
                write_manifest(directory, describe(updated, target, next_id), options.fault_injector);
                inject(options.fault_injector, "flush.after_manifest");
                tables = std::move(updated);
                checkpoint = target;
                checkpoint_wal();
                immutable.reset(); immutable_bytes = 0;
                ++counters.flushes;
                flushed = true;
                cv.notify_all();
                continue;
            }
            const auto ticket = compact_requested;
            std::size_t first = 0, count = tables.size();
            if (ticket == compact_completed) {
                // Merge a small contiguous run, preserving sequence order across
                // the untouched tables on either side.
                count = std::max<std::size_t>(2, options.compaction_table_trigger / 2);
                std::uint64_t bytes = 0;
                for (std::size_t i = 0; i < count; ++i) bytes += tables[i]->bytes;
                auto best = bytes;
                for (auto i = count; i < tables.size(); ++i) {
                    bytes -= tables[i - count]->bytes;
                    bytes += tables[i]->bytes;
                    if (bytes < best) {
                        best = bytes;
                        first = i - count + 1;
                    }
                }
            }
            const auto start = tables.begin() + first;
            const auto end = start + count;
            const Tables inputs(start, end);
            Tables replacement(tables.begin(), start);
            const Tables remaining(end, tables.end());
            const auto floor = oldest_snapshot();
            const auto path = allocate_table();
            guard.unlock();
            inject(options.fault_injector, "compaction.merge");
            TableMerge merged(inputs, {});
            TableWriter output(path, options);
            std::uint64_t before = 0, after = 0;
            while (!merged.empty()) {
                const auto key = merged.front().key;
                bool kept_base = false;
                while (!merged.empty() && merged.front().key == key) {
                    const auto record = merged.next();
                    ++before;
                    if (record.sequence <= floor) {
                        if (kept_base) continue;
                        kept_base = true;
                        // Preserve a base tombstone if an older table could hold its key.
                        if (first == 0 && record.tombstone) continue;
                    }
                    output.append(record);
                    ++after;
                }
            }
            if (auto table = output.finish()) replacement.push_back(std::move(table));
            replacement.insert(replacement.end(), remaining.begin(), remaining.end());
            inject(options.fault_injector, "compaction.before_publish");
            guard.lock();
            healthy();
            write_manifest(directory, describe(replacement, checkpoint, next_id), options.fault_injector);
            inject(options.fault_injector, "compaction.after_manifest");
            tables = std::move(replacement);
            for (const auto& table : inputs) table->retired = true;
            cache.clear(); lru.clear(); cache_size = 0;
            ++counters.compactions;
            counters.versions_reclaimed += before - after;
            compact_completed = ticket;
            flushed = false;
            cv.notify_all();
        }
    } catch (...) {
        if (!guard.owns_lock()) guard.lock();
        if (!error) error = std::current_exception();
        cv.notify_all();
    }
}

void Store::Impl::flush() {
    std::unique_lock<std::mutex> guard(mutex);
    healthy();
    const auto target = sequence;
    flush_target = std::max(flush_target, target);
    cv.notify_all();
    cv.wait(guard, [&] { return error || checkpoint >= target; });
    healthy();
}

} // namespace kv
