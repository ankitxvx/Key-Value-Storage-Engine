#pragma once
#include "kv/store.hpp"
#include "bloom.hpp"
#include "codec.hpp"
#include <queue>

namespace kv::detail {
struct Block {
    std::string first_key;
    std::uint64_t offset, end;
};
struct Table {
    fs::path path;
    std::vector<Block> index;
    Bloom bloom;
    std::uint64_t max_sequence = 0, bytes = 0, records = 0;
    bool retired = false;
    ~Table();
};
using Tables = std::vector<std::shared_ptr<Table>>;
fs::path index_path(const fs::path& table);

class TableMerge {
public:
    TableMerge(const Tables& tables, std::string_view begin);
    TableMerge(const TableMerge&) = delete;
    TableMerge& operator=(const TableMerge&) = delete;
    bool empty() const { return ready_.empty(); }
    const Record& front() const { return inputs_[ready_.top()].record; }
    Record next();

private:
    struct Input {
        std::unique_ptr<File> file;
        std::uint64_t offset, end;
        Record record;
        bool advance();
    };
    struct Later {
        const std::vector<Input>& inputs;
        bool operator()(std::size_t a, std::size_t b) const;
    };
    std::vector<Input> inputs_;
    std::priority_queue<std::size_t, std::vector<std::size_t>, Later> ready_{Later{inputs_}};
};

class TableWriter {
public:
    TableWriter(const fs::path& path, const Options& options);
    void append(const Record& record);
    std::shared_ptr<Table> finish();

private:
    fs::path path_, temp_;
    const Options& options_;
    std::unique_ptr<File> output_;
    std::string previous_key_;
    std::uint64_t count_ = 0, keys_ = 0;
};

std::shared_ptr<Table> load_table(const fs::path& path, const Options& options);
std::shared_ptr<Table> write_table(const fs::path& path, const MemTable& data, const Options& options);
std::vector<Record> read_block(const Table& table, const Block& block);
} // namespace kv::detail
