#include "detail/engine.hpp"
#include <algorithm>

namespace kv {

namespace {

const Record* visible_record(const std::vector<Record>& versions, std::uint64_t visible) {
    const auto next = std::upper_bound(versions.begin(), versions.end(), visible,
        [](auto sequence, const Record& record) { return sequence < record.sequence; });
    return next == versions.begin() ? nullptr : &*std::prev(next);
}

} // namespace

std::shared_ptr<const std::vector<Record>> Store::Impl::block(const Table& table, const Block& part) const {
    const auto key = std::make_pair(table.path.filename().string(), part.offset);
    {
        std::lock_guard<std::mutex> guard(mutex);
        const auto found = cache.find(key);
        if (found != cache.end()) {
            ++counters.cache_hits;
            lru.splice(lru.begin(), lru, found->second);
            return found->second->records;
        }
        ++counters.cache_misses;
        ++counters.disk_block_reads;
    }
    auto records = std::make_shared<const std::vector<Record>>(read_block(table, part));
    std::size_t size = sizeof(Cached) + key.first.size();
    for (const auto& r : *records) size += sizeof(Record) + r.key.size() + r.value.size();
    if (size <= options.cache_bytes) {
        std::lock_guard<std::mutex> guard(mutex);
        if (table.retired || cache.find(key) != cache.end()) return records;
        while (cache_size > options.cache_bytes - size && !lru.empty()) {
            cache_size -= lru.back().bytes; cache.erase(lru.back().key); lru.pop_back();
        }
        lru.push_front({key, records, size}); cache[key] = lru.begin(); cache_size += size;
    }
    return records;
}

const Record* Store::Impl::mem_read(const MemTable& data, std::string_view key, std::uint64_t visible) {
    const auto it = data.find(key);
    return it == data.end() ? nullptr : visible_record(it->second, visible);
}

std::optional<std::string> Store::Impl::read(std::string_view key, std::optional<std::uint64_t> requested) const {
    std::unique_lock<std::mutex> guard(mutex);
    healthy();
    const auto start = std::chrono::steady_clock::now();
    ++counters.reads;
    std::optional<std::string> result;
    const auto visible = requested.value_or(sequence);
    const Record* r = mem_read(memtable, key, visible);
    if (!r && immutable) r = mem_read(*immutable, key, visible);
    if (r) {
        if (!r->tombstone) result = r->value;
        counters.read_latency_ns += elapsed_ns(start);
        return result;
    }
    const auto captured = tables;
    guard.unlock();
    std::uint64_t bloom_checks = 0, bloom_negatives = 0;
    for (auto table = captured.rbegin(); table != captured.rend(); ++table) {
        ++bloom_checks;
        if (!(*table)->bloom.may_contain(key)) { ++bloom_negatives; continue; }
        const auto& index = (*table)->index;
        auto part = std::upper_bound(index.begin(), index.end(), key,
            [](auto k, const Block& b) { return k < b.first_key; });
        if (part == index.begin()) continue;
        const auto records = block(**table, *--part);
        auto candidate = std::lower_bound(records->begin(), records->end(), key,
            [](const Record& item, auto k) { return item.key < k; });
        const auto key_end = std::upper_bound(candidate, records->end(), key,
            [](auto k, const Record& item) { return k < item.key; });
        candidate = std::lower_bound(candidate, key_end, visible,
            [](const Record& item, auto seq) { return item.sequence > seq; });
        if (candidate != key_end) {
            if (!candidate->tombstone) result = candidate->value;
            break;
        }
    }
    guard.lock();
    counters.bloom_checks += bloom_checks;
    counters.bloom_negatives += bloom_negatives;
    counters.read_latency_ns += elapsed_ns(start);
    return result;
}

void Store::Impl::scan(std::string_view begin, std::optional<std::string_view> end,
                       std::optional<std::uint64_t> requested, const ScanVisitor& visit) const {
    if (end && begin > *end) throw std::invalid_argument("Reversed scan bounds");
    std::vector<Record> active;
    std::shared_ptr<const MemTable> frozen;
    Tables captured;
    std::uint64_t visible;
    {
        std::lock_guard<std::mutex> guard(mutex);
        healthy();
        ++counters.scans;
        visible = requested.value_or(sequence);
        if (end && begin == *end) return;
        for (auto it = memtable.lower_bound(begin); it != memtable.end() && (!end || it->first < *end); ++it) {
            if (const auto* record = visible_record(it->second, visible)) active.push_back(*record);
        }
        frozen = immutable;
        captured = tables;
    }

    TableMerge disk(captured, begin);
    auto row = active.begin();
    const MemTable empty;
    const auto& memory = frozen ? *frozen : empty;
    auto frozen_row = memory.lower_bound(begin);
    while (row != active.end() || frozen_row != memory.end() || !disk.empty()) {
        const std::string* first = disk.empty() ? nullptr : &disk.front().key;
        if (row != active.end() && (!first || row->key < *first)) first = &row->key;
        if (frozen_row != memory.end() && (!first || frozen_row->first < *first)) first = &frozen_row->first;
        const auto key = *first;
        if (end && key >= *end) break;

        const Record* selected = nullptr;
        if (row != active.end() && row->key == key) selected = &*row++;
        if (frozen_row != memory.end() && frozen_row->first == key) {
            const auto* candidate = visible_record(frozen_row++->second, visible);
            if (candidate && (!selected || candidate->sequence > selected->sequence)) selected = candidate;
        }
        Record disk_record;
        while (!disk.empty() && disk.front().key == key) {
            auto candidate = disk.next();
            if (candidate.sequence <= visible && (!selected || candidate.sequence > selected->sequence)) {
                disk_record = std::move(candidate);
                selected = &disk_record;
            }
        }
        if (selected && !selected->tombstone && !visit(key, selected->value)) break;
    }
}

} // namespace kv
