#include "detail/sstable.hpp"
#include <algorithm>
#include <cstring>

namespace kv::detail {

constexpr char table_magic[] = "KVST0001";
constexpr char index_magic[] = "KVIX0001";

fs::path index_path(const fs::path& path) {
    auto index = path;
    index += ".idx";
    return index;
}

Table::~Table() {
    if (retired) {
        std::error_code ignored;
        fs::remove(path, ignored);
        fs::remove(index_path(path), ignored);
    }
}

namespace {

std::uint64_t table_timestamp(const fs::path& path) {
    return static_cast<std::uint64_t>(fs::last_write_time(path).time_since_epoch().count());
}

bool read_index(Table& table, const Options& options) {
    File file(index_path(table.path), "rb");
    char header[16];
    if (file.read(header, sizeof(header)) != sizeof(header) || std::memcmp(header, index_magic, 8)) return false;
    const auto len = u32(header + 8);
    if (len < 60 || len > max_record) return false;
    std::string body(len, '\0');
    if (file.read(body.data(), len) != len || crc32(body) != u32(header + 12)) return false;
    const auto size = u64(body.data());
    const auto count = u64(body.data() + 48);
    const auto bloom_size = u32(body.data() + 56);
    if (size != fs::file_size(table.path) || u64(body.data() + 8) != table_timestamp(table.path) ||
        u64(body.data() + 16) != table.records || u64(body.data() + 32) != options.block_bytes ||
        u64(body.data() + 40) != options.bloom_bits_per_key || bloom_size > len - 60 ||
        count > (len - 60 - bloom_size) / 12 || count > table.records ||
        (count == 0) != (size == 16) || (count == 0) != (table.records == 0)) return false;

    std::vector<Block> index;
    index.reserve(static_cast<std::size_t>(count));
    std::size_t pos = 60 + bloom_size;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (body.size() - pos < 12) return false;
        const auto offset = u64(body.data() + pos);
        const auto key_size = u32(body.data() + pos + 8);
        pos += 12;
        if (key_size > body.size() - pos || offset >= size) return false;
        auto key = body.substr(pos, key_size);
        if (index.empty()) {
            if (offset != 16) return false;
        } else {
            if (offset <= index.back().offset || key <= index.back().first_key) return false;
            index.back().end = offset;
        }
        index.push_back({std::move(key), offset, size});
        pos += key_size;
    }
    if (pos != body.size()) return false;
    table.bloom.bits.assign(body.begin() + 60, body.begin() + 60 + bloom_size);
    table.index = std::move(index);
    table.bytes = size;
    table.max_sequence = u64(body.data() + 24);
    return true;
}

void save_index(const Table& table, const Options& options) {
    if (options.verify_tables_on_open || table.bloom.bits.size() > max_record - 60) return;
    std::string body;
    append_u64(body, table.bytes);
    append_u64(body, table_timestamp(table.path));
    append_u64(body, table.records);
    append_u64(body, table.max_sequence);
    append_u64(body, options.block_bytes);
    append_u64(body, options.bloom_bits_per_key);
    append_u64(body, table.index.size());
    append_u32(body, static_cast<std::uint32_t>(table.bloom.bits.size()));
    body.append(table.bloom.bits.begin(), table.bloom.bits.end());
    for (const auto& part : table.index) {
        if (body.size() + 12 + part.first_key.size() > max_record) return;
        append_u64(body, part.offset);
        append_u32(body, static_cast<std::uint32_t>(part.first_key.size()));
        body += part.first_key;
    }
    const auto path = index_path(table.path);
    auto temp = path;
    temp += ".tmp";
    {
        File file(temp, "wb");
        std::string header(index_magic, 8);
        append_u32(header, static_cast<std::uint32_t>(body.size()));
        append_u32(header, crc32(body));
        file.write(header);
        file.write(body);
        file.sync();
    }
    publish(temp, path);
}

std::shared_ptr<Table> load_table(const fs::path& path, const Options& options, std::uint64_t known_keys) {
    File file(path, "rb");
    char header[16];
    if (file.read(header, sizeof(header)) != sizeof(header) ||
        std::memcmp(header, table_magic, 8) != 0) fail("Invalid SSTable header");
    const auto count = u64(header + 8);
    auto table = std::make_shared<Table>();
    table->path = path;
    table->records = count;
    if (!options.verify_tables_on_open && !known_keys && fs::exists(index_path(path))) {
        try {
            if (read_index(*table, options)) return table;
        } catch (const std::runtime_error&) {
            // The index can be rebuilt from the table if its cache file is inaccessible.
        }
    }
    std::uint64_t offset = 16;
    std::string previous_key;
    std::uint64_t previous_seq = 0;
    std::vector<std::uint64_t> hashes;
    if (options.bloom_bits_per_key && known_keys)
        table->bloom.bits.resize(std::max<std::size_t>(8, (known_keys * options.bloom_bits_per_key + 7) / 8));
    for (std::uint64_t i = 0; i < count; ++i) {
        Record r;
        const auto start = offset;
        if (!read_record(file, r, offset, false)) fail("Incomplete SSTable");
        if (i && (r.key < previous_key || (r.key == previous_key && r.sequence >= previous_seq)))
            fail("Unsorted SSTable");
        if (!i || r.key != previous_key) {
            if (options.bloom_bits_per_key) {
                if (known_keys) table->bloom.add(r.key);
                else hashes.push_back(Bloom::hash(r.key));
            }
            if (table->index.empty() || start - table->index.back().offset >= options.block_bytes) {
                if (!table->index.empty()) table->index.back().end = start;
                table->index.push_back({r.key, start, 0});
            }
        }
        table->max_sequence = std::max(table->max_sequence, r.sequence);
        previous_key = r.key;
        previous_seq = r.sequence;
    }
    if (!table->index.empty()) table->index.back().end = offset;
    char extra;
    if (file.read(&extra, 1)) fail("Trailing SSTable data");
    table->bytes = offset;
    if (!hashes.empty()) {
        table->bloom.bits.resize(std::max<std::size_t>(8, (hashes.size() * options.bloom_bits_per_key + 7) / 8));
        for (const auto hash : hashes) table->bloom.add_hash(hash);
    }
    try {
        save_index(*table, options);
    } catch (const std::runtime_error&) {
        // Index persistence is optional. The in-memory copy is already complete.
    }
    return table;
}

} // namespace

std::shared_ptr<Table> load_table(const fs::path& path, const Options& options) {
    return load_table(path, options, 0);
}

TableMerge::TableMerge(const Tables& tables, std::string_view begin) {
    inputs_.reserve(tables.size());
    for (const auto& table : tables) {
        const auto& index = table->index;
        if (index.empty()) continue;
        auto block = std::upper_bound(index.begin(), index.end(), begin,
            [](auto key, const Block& part) { return key < part.first_key; });
        if (block != index.begin()) --block;
        Input input{std::make_unique<File>(table->path, "rb"), block->offset, table->bytes, {}};
        input.file->seek(input.offset);
        while (input.advance()) {
            if (input.record.key < begin) continue;
            inputs_.push_back(std::move(input));
            ready_.push(inputs_.size() - 1);
            break;
        }
    }
}

bool TableMerge::Input::advance() {
    if (offset == end) return false;
    if (!read_record(*file, record, offset, false) || offset > end) fail("Invalid SSTable record");
    return true;
}

bool TableMerge::Later::operator()(std::size_t a, std::size_t b) const {
    const auto& left = inputs[a].record;
    const auto& right = inputs[b].record;
    if (left.key != right.key) return left.key > right.key;
    return left.sequence < right.sequence;
}

Record TableMerge::next() {
    const auto index = ready_.top();
    ready_.pop();
    auto& input = inputs_[index];
    auto record = std::move(input.record);
    if (input.advance()) ready_.push(index);
    else input.file.reset();
    return record;
}

TableWriter::TableWriter(const fs::path& path, const Options& options)
    : path_(path), temp_(path), options_(options) { temp_ += ".tmp"; }

void TableWriter::append(const Record& record) {
    if (!output_) {
        output_ = std::make_unique<File>(temp_, "wb");
        std::string header(table_magic, 8);
        append_u64(header, 0);
        inject(options_.fault_injector, "table.write");
        output_->write(header);
    }
    inject(options_.fault_injector, "table.record");
    output_->write(encode(record));
    if (!count_ || previous_key_ != record.key) {
        previous_key_ = record.key;
        ++keys_;
    }
    ++count_;
}

std::shared_ptr<Table> TableWriter::finish() {
    if (!output_) return {};
    std::string count;
    append_u64(count, count_);
    output_->seek(8);
    output_->write(count);
    inject(options_.fault_injector, "table.sync");
    output_->sync();
    output_.reset();
    inject(options_.fault_injector, "table.publish");
    publish(temp_, path_);
    return load_table(path_, options_, keys_);
}

std::shared_ptr<Table> write_table(const fs::path& path, const MemTable& data, const Options& options) {
    TableWriter output(path, options);
    for (const auto& pair : data)
        for (auto it = pair.second.rbegin(); it != pair.second.rend(); ++it)
            output.append(*it);
    return output.finish();
}

std::vector<Record> read_block(const Table& table, const Block& block) {
    File file(table.path, "rb");
    file.seek(block.offset);
    auto offset = block.offset;
    std::vector<Record> result;
    while (offset < block.end) {
        Record r;
        if (!read_record(file, r, offset, false) || offset > block.end) fail("Invalid SSTable block");
        result.push_back(std::move(r));
    }
    return result;
}

} // namespace kv::detail
