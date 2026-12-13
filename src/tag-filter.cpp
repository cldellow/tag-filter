// tag-filter: filter an OSM PBF file by tags, like
//
//   osmium tags-filter INPUT nwr/boundary=administrative,place wr/leisure=park ... -o OUTPUT
//
// with osmium's default of adding referenced objects: the output has every
// object whose tags match, the nodes and ways in matching relations, the
// relations in those relations (recursively) with their nodes and ways, and
// the nodes of every way written.
//
// It never builds OSM objects. Each block's string table is checked against
// the filters once, so matching a tag is an array lookup; kept ways and
// relations are copied byte for byte; only node blocks are re-encoded. All
// passes run on every core over a memory-mapped file, and only the blocks of
// the types a pass needs are read when the file is sorted (Sort.Type_then_ID).

#include <libdeflate.h>
#include <protozero/pbf_reader.hpp>
#include <protozero/pbf_writer.hpp>

#include <fcntl.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using u64 = std::uint64_t;
using i64 = std::int64_t;

bool verbose = false;
const auto start_time = std::chrono::steady_clock::now();

void log(const char* fmt, const std::string& arg = {}) {
    if (!verbose) {
        return;
    }
    const auto secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
    std::fprintf(stderr, "[%6.1fs] ", secs);
    std::fprintf(stderr, fmt, arg.c_str());
    std::fputc('\n', stderr);
}

std::string_view sv(protozero::data_view v) noexcept {
    return {v.data(), v.size()};
}

// ---------------------------------------------------------------------------
// A set of ids as a bitmap in lazily allocated memory, safe to set from
// several threads at once.

class IdSet {
    u64* m_words = nullptr;
    std::size_t m_nwords;

public:
    explicit IdSet(u64 max_id) : m_nwords(max_id / 64 + 1) {
        void* p = ::mmap(nullptr, m_nwords * 8, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) {
            throw std::runtime_error{"can't allocate id set"};
        }
        m_words = static_cast<u64*>(p);
    }
    IdSet(const IdSet&) = delete;
    IdSet& operator=(const IdSet&) = delete;
    ~IdSet() {
        ::munmap(m_words, m_nwords * 8);
    }

    void set(i64 sid) {
        const auto id = static_cast<u64>(sid);
        if (id / 64 >= m_nwords) {
            throw std::runtime_error{"id out of range: " + std::to_string(sid)};
        }
        const u64 bit = 1ULL << (id & 63U);
        u64* word = &m_words[id >> 6U];
        if ((__atomic_load_n(word, __ATOMIC_RELAXED) & bit) == 0) {
            __atomic_fetch_or(word, bit, __ATOMIC_RELAXED);
        }
    }

    // Set and return whether it was set before.
    bool test_and_set(i64 sid) {
        const auto id = static_cast<u64>(sid);
        const u64 bit = 1ULL << (id & 63U);
        return (__atomic_fetch_or(&m_words[id >> 6U], bit, __ATOMIC_RELAXED) & bit) != 0;
    }

    bool get(i64 sid) const noexcept {
        const auto id = static_cast<u64>(sid);
        if (id / 64 >= m_nwords) {
            return false;
        }
        return ((__atomic_load_n(&m_words[id >> 6U], __ATOMIC_RELAXED) >> (id & 63U)) & 1U) != 0;
    }
};

// ---------------------------------------------------------------------------
// Filters: "nwr/key=v1,v2" or "wr/key" (any value). Each rule is a bit.

enum : unsigned { t_node = 0, t_way = 1, t_relation = 2 };

class Filter {
    struct masks {
        u64 key = 0;   // rules with this key
        u64 value = 0; // rules listing this value
    };
    std::unordered_map<std::string, masks> m_strings;
    std::vector<bool> m_lengths; // the lengths of the strings in m_strings
    u64 m_any_value = 0;   // rules matching any value
    u64 m_type_masks[3] = {0, 0, 0};
    unsigned m_count = 0;

public:
    void add(const std::string& expr) {
        if (m_count == 64) {
            throw std::runtime_error{"at most 64 filter expressions"};
        }
        const u64 bit = 1ULL << m_count++;

        std::string rest = expr;
        unsigned types = 7;
        const auto slash = rest.find('/');
        if (slash != std::string::npos) {
            types = 0;
            for (char c : rest.substr(0, slash)) {
                switch (c) {
                    case 'n': types |= 1U << t_node; break;
                    case 'w': types |= 1U << t_way; break;
                    case 'r': types |= 1U << t_relation; break;
                    default: throw std::runtime_error{"bad object types in: " + expr};
                }
            }
            rest = rest.substr(slash + 1);
        }
        for (unsigned t = 0; t < 3; ++t) {
            if (types & (1U << t)) {
                m_type_masks[t] |= bit;
            }
        }

        const auto eq = rest.find('=');
        add_string(rest.substr(0, eq)).key |= bit;
        if (eq == std::string::npos) {
            m_any_value |= bit;
            return;
        }
        std::string values = rest.substr(eq + 1);
        std::size_t pos = 0;
        while (true) {
            const auto comma = values.find(',', pos);
            add_string(values.substr(pos, comma - pos)).value |= bit;
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
    }

    masks& add_string(const std::string& str) {
        if (m_lengths.size() <= str.size()) {
            m_lengths.resize(str.size() + 1, false);
        }
        m_lengths[str.size()] = true;
        return m_strings[str];
    }

    u64 type_mask(unsigned type) const noexcept {
        return m_type_masks[type];
    }

    // For each string of a block's string table: the rules it is the key
    // of, and the rules it is an acceptable value for.
    void classify(const std::vector<std::string_view>& strings, std::vector<u64>& keys, std::vector<u64>& values) const {
        keys.assign(strings.size(), 0);
        values.assign(strings.size(), m_any_value);
        std::string tmp;
        for (std::size_t i = 0; i < strings.size(); ++i) {
            // Most strings can be ruled out by their length alone.
            const auto size = strings[i].size();
            if (size >= m_lengths.size() || !m_lengths[size]) {
                continue;
            }
            tmp.assign(strings[i]);
            const auto it = m_strings.find(tmp);
            if (it != m_strings.end()) {
                keys[i] = it->second.key;
                values[i] |= it->second.value;
            }
        }
    }
};

// ---------------------------------------------------------------------------
// The input file and its blobs.

struct BlobRef {
    std::size_t start;    // offset of the 4-byte header length
    std::size_t data;     // offset of the Blob message
    std::size_t data_size;
};

class InputFile {
    int m_fd = -1;
    std::size_t m_size = 0;

public:
    std::vector<BlobRef> blobs; // blobs[0] is the header
    bool sorted = false;

    explicit InputFile(const std::string& path) {
        m_fd = ::open(path.c_str(), O_RDONLY);
        if (m_fd < 0) {
            throw std::runtime_error{"can't open " + path};
        }
        struct stat st{};
        ::fstat(m_fd, &st);
        m_size = static_cast<std::size_t>(st.st_size);
        ::posix_fadvise(m_fd, 0, 0, POSIX_FADV_SEQUENTIAL);

        // Read the blob headers with pread: faulting them in through the
        // mapping, one page per block, is far slower.
        std::string buf(64, '\0');
        std::size_t off = 0;
        while (off + 4 <= m_size) {
            auto n = ::pread(m_fd, buf.data(), 64, static_cast<off_t>(off));
            if (n < 4) {
                throw std::runtime_error{"read failed"};
            }
            const auto* b = reinterpret_cast<const unsigned char*>(buf.data());
            const std::size_t hlen = (std::size_t{b[0]} << 24U) | (std::size_t{b[1]} << 16U) | (std::size_t{b[2]} << 8U) | b[3];
            if (hlen + 4 > static_cast<std::size_t>(n)) {
                std::string big(hlen + 4, '\0');
                if (::pread(m_fd, big.data(), hlen + 4, static_cast<off_t>(off)) != static_cast<ssize_t>(hlen + 4)) {
                    throw std::runtime_error{"read failed"};
                }
                buf = big;
            }
            protozero::pbf_reader header{buf.data() + 4, hlen};
            std::string_view type;
            std::size_t datasize = 0;
            while (header.next()) {
                if (header.tag() == 1) {
                    type = sv(header.get_view());
                } else if (header.tag() == 3) {
                    datasize = static_cast<std::size_t>(header.get_int32());
                } else {
                    header.skip();
                }
            }
            if (blobs.empty() ? type != "OSMHeader" : type != "OSMData") {
                throw std::runtime_error{"unexpected blob type: " + std::string{type}};
            }
            blobs.push_back({off, off + 4 + hlen, datasize});
            off += 4 + hlen + datasize;
            if (buf.size() != 64) {
                buf.assign(64, '\0');
            }
        }
        if (off != m_size || blobs.empty()) {
            throw std::runtime_error{"truncated or empty PBF file"};
        }
    }

    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    ~InputFile() {
        ::close(m_fd);
    }

    // Read size bytes at offset into buffer.
    std::string_view read(std::size_t offset, std::size_t size, std::string& buffer) const {
        buffer.resize(size);
        std::size_t done = 0;
        while (done < size) {
            const auto n = ::pread(m_fd, buffer.data() + done, size - done, static_cast<off_t>(offset + done));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                throw std::runtime_error{"read failed"};
            }
            done += static_cast<std::size_t>(n);
        }
        return buffer;
    }

    // The Blob message of blob i, read into buffer. Reading with pread
    // rather than through a mapping: with a file larger than the page
    // cache, evicting mapped pages makes every thread flush its TLB.
    std::string_view blob(std::size_t i, std::string& buffer) const {
        return read(blobs[i].data, blobs[i].data_size, buffer);
    }

    // Blob i with its header, as it is in the file.
    std::string whole_blob(std::size_t i) const {
        std::string buffer;
        read(blobs[i].start, blobs[i].data + blobs[i].data_size - blobs[i].start, buffer);
        return buffer;
    }
};

// Per-thread state.
struct Worker {
    libdeflate_decompressor* decompressor = libdeflate_alloc_decompressor();
    libdeflate_compressor* compressor = nullptr;
    std::string raw;
    std::string block;
    Worker() = default;
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    ~Worker() {
        libdeflate_free_decompressor(decompressor);
        if (compressor) {
            libdeflate_free_compressor(compressor);
        }
    }
};

void decompress(std::string_view blob, Worker& w) {
    protozero::pbf_reader r{blob.data(), blob.size()};
    std::string_view zlib;
    std::size_t raw_size = 0;
    while (r.next()) {
        switch (r.tag()) {
            case 1: { const auto v = sv(r.get_view()); w.block.assign(v); return; }
            case 2: raw_size = static_cast<std::size_t>(r.get_int32()); break;
            case 3: zlib = sv(r.get_view()); break;
            default: r.skip();
        }
    }
    if (zlib.empty()) {
        throw std::runtime_error{"unsupported blob compression"};
    }
    w.block.resize(raw_size);
    std::size_t actual = 0;
    if (libdeflate_zlib_decompress(w.decompressor, zlib.data(), zlib.size(), w.block.data(), raw_size, &actual) != LIBDEFLATE_SUCCESS || actual != raw_size) {
        throw std::runtime_error{"zlib decompression failed"};
    }
}

struct Block {
    std::string_view stringtable; // the StringTable message
    std::vector<std::string_view> strings;
    std::vector<std::string_view> groups;
    std::vector<std::pair<int, std::string_view>> settings; // granularity etc., copied as they are
    std::string settings_raw;

    void parse(const std::string& data) {
        strings.clear();
        groups.clear();
        settings_raw.clear();
        protozero::pbf_reader r{data};
        while (r.next()) {
            switch (r.tag()) {
                case 1: {
                    stringtable = sv(r.get_view());
                    protozero::pbf_reader st{stringtable.data(), stringtable.size()};
                    while (st.next(1)) {
                        strings.push_back(sv(st.get_view()));
                    }
                    break;
                }
                case 2:
                    groups.push_back(sv(r.get_view()));
                    break;
                default: {
                    // granularity (17), date_granularity (18), lat_offset (19),
                    // lon_offset (20): varints, re-written as they are
                    protozero::pbf_writer w{settings_raw};
                    if (r.wire_type() != protozero::pbf_wire_type::varint) {
                        throw std::runtime_error{"unexpected field in PrimitiveBlock"};
                    }
                    w.add_uint64(r.tag(), r.get_uint64());
                }
            }
        }
    }
};

// The type of the first group of a block: 0 node, 1 way, 2 relation, 3 other.
int group_type(std::string_view group) {
    protozero::pbf_reader g{group.data(), group.size()};
    if (!g.next()) {
        return 3;
    }
    switch (g.tag()) {
        case 1:
        case 2: return t_node;
        case 3: return t_way;
        case 4: return t_relation;
        default: return 3;
    }
}

bool is_sorted_header(const InputFile& in, Worker& w) {
    decompress(in.blob(0, w.raw), w);
    protozero::pbf_reader r{w.block};
    while (r.next()) {
        if (r.tag() == 5 && sv(r.get_view()) == "Sort.Type_then_ID") {
            return true;
        }
        if (r.tag() != 5) {
            r.skip();
        }
    }
    return false;
}

// Run fn(i, worker) for i in [begin, end) on all threads.
void parallel_for(std::size_t begin, std::size_t end, unsigned threads, const std::function<void(std::size_t, Worker&)>& fn) {
    std::atomic<std::size_t> next{begin};
    std::vector<std::thread> pool;
    std::exception_ptr error;
    std::mutex error_mutex;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&]() {
            Worker w;
            try {
                for (std::size_t i = next++; i < end; i = next++) {
                    fn(i, w);
                }
            } catch (...) {
                const std::lock_guard<std::mutex> lock{error_mutex};
                error = std::current_exception();
                next = end;
            }
        });
    }
    for (auto& t : pool) {
        t.join();
    }
    if (error) {
        std::rethrow_exception(error);
    }
}

// Like parallel_for, but produce(i) returns a string, and consume() gets them
// in order of i on the calling thread. At most `window` results wait.
void ordered_parallel(std::size_t begin, std::size_t end, unsigned threads,
                      const std::function<std::string(std::size_t, Worker&)>& produce,
                      const std::function<void(const std::string&)>& consume) {
    const std::size_t window = threads * 8;
    std::vector<std::string> slots(window);
    std::vector<char> ready(window, 0);
    std::mutex mutex;
    std::condition_variable cv_ready;
    std::condition_variable cv_space;
    std::size_t written = begin;
    std::atomic<std::size_t> next{begin};
    std::exception_ptr error;
    bool failed = false;

    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&]() {
            Worker w;
            try {
                for (std::size_t i = next++; i < end; i = next++) {
                    {
                        std::unique_lock<std::mutex> lock{mutex};
                        cv_space.wait(lock, [&] { return failed || i < written + window; });
                        if (failed) {
                            return;
                        }
                    }
                    std::string out = produce(i, w);
                    {
                        const std::lock_guard<std::mutex> lock{mutex};
                        slots[i % window] = std::move(out);
                        ready[i % window] = 1;
                    }
                    cv_ready.notify_all();
                }
            } catch (...) {
                const std::lock_guard<std::mutex> lock{mutex};
                if (!error) {
                    error = std::current_exception();
                }
                failed = true;
                cv_ready.notify_all();
                cv_space.notify_all();
            }
        });
    }

    std::string out;
    for (std::size_t i = begin; i < end; ++i) {
        {
            std::unique_lock<std::mutex> lock{mutex};
            cv_ready.wait(lock, [&] { return failed || ready[i % window]; });
            if (failed) {
                break;
            }
            out = std::move(slots[i % window]);
            ready[i % window] = 0;
            written = i + 1;
        }
        cv_space.notify_all();
        consume(out);
    }
    for (auto& t : pool) {
        t.join();
    }
    if (error) {
        std::rethrow_exception(error);
    }
}

// ---------------------------------------------------------------------------

class TagsFilter {
    const InputFile& m_in;
    const Filter& m_filter;
    unsigned m_threads;

    std::size_t m_way_start;      // first way block
    std::size_t m_relation_start; // first relation block

    bool m_ways_written = false; // by ways_pass(), to the ways file

    // Chunks of up to 32 input blocks in [begin, end), each packed into
    // full output blocks by one task.
    static std::vector<std::pair<std::size_t, std::size_t>> make_chunks(std::size_t begin, std::size_t end) {
        constexpr std::size_t chunk_size = 32;
        std::vector<std::pair<std::size_t, std::size_t>> chunks;
        for (std::size_t b = begin; b < end; b += chunk_size) {
            chunks.emplace_back(b, std::min(b + chunk_size, end));
        }
        return chunks;
    }

    IdSet m_node_ref{1ULL << 35U};
    IdSet m_way_matched{1ULL << 32U};
    IdSet m_way_ref{1ULL << 32U};
    IdSet m_rel_matched{1ULL << 30U};
    IdSet m_rel_ref{1ULL << 30U};

    // Whether any tag in keys/vals (parallel index arrays) matches for type.
    template <typename TRange>
    static bool matches(const TRange& keys, const TRange& vals, const std::vector<u64>& km, const std::vector<u64>& vm, u64 type_mask) {
        auto v = vals.begin();
        for (auto k = keys.begin(); k != keys.end() && v != vals.end(); ++k, ++v) {
            if (km[*k] & vm[*v] & type_mask) {
                return true;
            }
        }
        return false;
    }

    // Binary search for the first data block whose first group's type is >= type.
    std::size_t first_block_of(int type, std::size_t lo, std::size_t hi, Worker& w) const {
        Block block;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            decompress(m_in.blob(mid, w.raw), w);
            block.parse(w.block);
            const int t = block.groups.empty() ? 3 : group_type(block.groups.front());
            if (t >= type) {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        return lo;
    }

    void add_members(std::string_view relation, bool nodes_and_ways, std::vector<std::pair<i64, i64>>* edges) {
        protozero::pbf_reader r{relation.data(), relation.size()};
        i64 id = 0;
        protozero::iterator_range<protozero::pbf_reader::const_sint64_iterator> memids;
        protozero::iterator_range<protozero::pbf_reader::const_int32_iterator> types;
        while (r.next()) {
            switch (r.tag()) {
                case 1: id = r.get_int64(); break;
                case 9: memids = r.get_packed_sint64(); break;
                case 10: types = r.get_packed_enum(); break;
                default: r.skip();
            }
        }
        i64 ref = 0;
        auto t = types.begin();
        for (auto m = memids.begin(); m != memids.end() && t != types.end(); ++m, ++t) {
            ref += *m;
            switch (*t) {
                case 0: if (nodes_and_ways) { m_node_ref.set(ref); } break;
                case 1: if (nodes_and_ways) { m_way_ref.set(ref); } break;
                case 2: if (edges) { edges->emplace_back(id, ref); } break;
                default: break;
            }
        }
    }

public:
    TagsFilter(const InputFile& in, const Filter& filter, unsigned threads) :
        m_in(in), m_filter(filter), m_threads(threads) {
        Worker w;
        const std::size_t first = 1;
        const std::size_t end = m_in.blobs.size();
        if (m_in.sorted) {
            m_way_start = first_block_of(t_way, first, end, w);
            m_relation_start = first_block_of(t_relation, m_way_start, end, w);
        } else {
            m_way_start = first;
            m_relation_start = first;
        }
        log("blocks: %s", std::to_string(m_way_start - first) + " node, " +
                              std::to_string(m_relation_start - m_way_start) + " way, " +
                              std::to_string(end - m_relation_start) + " relation or other" +
                              (m_in.sorted ? "" : " (unsorted file: every pass reads every block)"));
    }

    // Matching relations; members of matching relations; relations in
    // those, recursively, and their members.
    void relations_pass() {
        log("relations: matching and their members");
        std::mutex mutex;
        std::vector<std::pair<i64, i64>> edges; // parent, child
        std::vector<i64> matched;
        const u64 type_mask = m_filter.type_mask(t_relation);
        parallel_for(m_relation_start, m_in.blobs.size(), m_threads, [&](std::size_t i, Worker& w) {
            Block block;
            decompress(m_in.blob(i, w.raw), w);
            block.parse(w.block);
            std::vector<u64> km;
            std::vector<u64> vm;
            m_filter.classify(block.strings, km, vm);
            std::vector<std::pair<i64, i64>> my_edges;
            std::vector<i64> my_matched;
            for (const auto group : block.groups) {
                protozero::pbf_reader g{group.data(), group.size()};
                while (g.next(4)) {
                    const auto rel = sv(g.get_view());
                    protozero::pbf_reader r{rel.data(), rel.size()};
                    i64 id = 0;
                    protozero::iterator_range<protozero::pbf_reader::const_uint32_iterator> keys;
                    protozero::iterator_range<protozero::pbf_reader::const_uint32_iterator> vals;
                    while (r.next()) {
                        switch (r.tag()) {
                            case 1: id = r.get_int64(); break;
                            case 2: keys = r.get_packed_uint32(); break;
                            case 3: vals = r.get_packed_uint32(); break;
                            default: r.skip();
                        }
                    }
                    const bool match = matches(keys, vals, km, vm, type_mask);
                    if (match) {
                        m_rel_matched.set(id);
                        my_matched.push_back(id);
                    }
                    add_members(rel, match, &my_edges);
                }
            }
            const std::lock_guard<std::mutex> lock{mutex};
            edges.insert(edges.end(), my_edges.begin(), my_edges.end());
            matched.insert(matched.end(), my_matched.begin(), my_matched.end());
        });
        log("relations: %s", std::to_string(matched.size()) + " match, " + std::to_string(edges.size()) + " relation members in all");

        // Relations in matching relations, recursively.
        std::sort(edges.begin(), edges.end());
        std::vector<i64> todo = matched;
        std::size_t children = 0;
        while (!todo.empty()) {
            const i64 parent = todo.back();
            todo.pop_back();
            auto it = std::lower_bound(edges.begin(), edges.end(), std::make_pair(parent, i64{INT64_MIN}));
            for (; it != edges.end() && it->first == parent; ++it) {
                if (!m_rel_ref.test_and_set(it->second)) {
                    ++children;
                    todo.push_back(it->second);
                }
            }
        }
        if (children == 0) {
            return;
        }
        log("relations: %s relations in matching relations; adding their members", std::to_string(children));
        parallel_for(m_relation_start, m_in.blobs.size(), m_threads, [&](std::size_t i, Worker& w) {
            Block block;
            decompress(m_in.blob(i, w.raw), w);
            block.parse(w.block);
            for (const auto group : block.groups) {
                protozero::pbf_reader g{group.data(), group.size()};
                while (g.next(4)) {
                    const auto rel = sv(g.get_view());
                    protozero::pbf_reader r{rel.data(), rel.size()};
                    if (r.next(1) && m_rel_ref.get(r.get_int64())) {
                        add_members(rel, true, nullptr);
                    }
                }
            }
        });
    }

    // Mark the block's matching ways, and the nodes of its matching and
    // referenced ways. Returns the number of matching ways.
    std::size_t match_ways(const Block& block) {
        const u64 type_mask = m_filter.type_mask(t_way);
        std::vector<u64> km;
        std::vector<u64> vm;
        m_filter.classify(block.strings, km, vm);
        std::size_t count = 0;
        for (const auto group : block.groups) {
            protozero::pbf_reader g{group.data(), group.size()};
            while (g.next(3)) {
                const auto way = sv(g.get_view());
                protozero::pbf_reader r{way.data(), way.size()};
                i64 id = 0;
                Varints keys;
                Varints vals;
                Varints refs;
                while (r.next()) {
                    switch (r.tag()) {
                        case 1: id = r.get_int64(); break;
                        case 2: keys = Varints{sv(r.get_view())}; break;
                        case 3: vals = Varints{sv(r.get_view())}; break;
                        case 8: refs = Varints{sv(r.get_view())}; break;
                        default: r.skip();
                    }
                }
                bool match = false;
                while (!keys.done() && !vals.done()) {
                    const auto k = keys.next();
                    const auto v = vals.next();
                    if (k >= km.size() || v >= vm.size()) {
                        throw std::runtime_error{"string index out of range"};
                    }
                    if (km[k] & vm[v] & type_mask) {
                        match = true;
                        break;
                    }
                }
                if (match) {
                    m_way_matched.set(id);
                    ++count;
                }
                if (match || m_way_ref.get(id)) {
                    i64 ref = 0;
                    while (!refs.done()) {
                        ref += refs.next_sint();
                        m_node_ref.set(ref);
                    }
                }
            }
        }
        return count;
    }

    // Matching ways, and the nodes of matching and referenced ways. For a
    // sorted file, the ways to write are known once their block is read, so
    // they are written here, to ways_path, and the write pass copies them
    // between the nodes and relations instead of reading the way blocks
    // again.
    void ways_pass(const std::string& ways_path, int level) {
        std::atomic<std::size_t> count{0};
        if (!m_in.sorted) {
            log("ways: matching, and nodes of the ways to write");
            parallel_for(m_way_start, m_in.blobs.size(), m_threads, [&](std::size_t i, Worker& w) {
                Block block;
                decompress(m_in.blob(i, w.raw), w);
                block.parse(w.block);
                count += match_ways(block);
            });
            log("ways: %s match", std::to_string(count.load()));
            return;
        }

        log("ways: matching, nodes of the ways to write, and writing them to %s", ways_path);
        FILE* out = std::fopen(ways_path.c_str(), "wb");
        if (!out) {
            throw std::runtime_error{"can't open " + ways_path + " for writing"};
        }
        std::vector<char> outbuf(8U << 20U);
        std::setvbuf(out, outbuf.data(), _IOFBF, outbuf.size());
        const auto chunks = make_chunks(m_way_start, m_relation_start);
        ordered_parallel(0, chunks.size(), m_threads, [&](std::size_t c, Worker& w) -> std::string {
            std::string result;
            OutBlock ob;
            StringMap smap;
            Block block;
            for (std::size_t i = chunks[c].first; i < chunks[c].second; ++i) {
                decompress(m_in.blob(i, w.raw), w);
                block.parse(w.block);
                if (block.groups.empty()) {
                    continue;
                }
                count += match_ways(block);
                smap.start(block.strings);
                add_ways_or_relations(block, ob, smap, result, w, level);
            }
            flush(ob, result, w, level);
            return result;
        }, [&](const std::string& blobs) {
            std::fwrite(blobs.data(), 1, blobs.size(), out);
        });
        if (std::fclose(out) != 0) {
            throw std::runtime_error{"write failed"};
        }
        m_ways_written = true;
        log("ways: %s match", std::to_string(count.load()));
    }

    // ---- Output blocks -------------------------------------------------

    static constexpr std::size_t max_objects = 8000;
    static constexpr std::size_t max_bytes = 8U << 20U;

    // An output block being filled: its string table, and the objects (of
    // one type) added so far.
    struct OutBlock {
        int type = -1; // t_node, t_way, t_relation; -1 when empty
        std::string settings; // granularity etc. of the input blocks
        bool has_info = false;
        bool has_visible = false;
        bool has_kv = false;

        std::vector<std::string> strings{std::string{}};
        std::unordered_map<std::string, uint32_t> index;
        std::size_t generation = 0; // changes when the string table is reset
        std::size_t count = 0;
        std::size_t bytes = 0;

        // nodes, absolute values
        std::vector<i64> ids, lats, lons, timestamps, changesets;
        std::vector<int32_t> versions, uids, user_sids, kv;
        std::vector<bool> visibles;

        // ways or relations: the group's content
        std::string objects;

        uint32_t add_string(std::string_view s) {
            const auto [it, inserted] = index.try_emplace(std::string{s}, static_cast<uint32_t>(strings.size()));
            if (inserted) {
                strings.emplace_back(s);
                bytes += s.size() + 2;
            }
            return it->second;
        }

        bool empty() const noexcept {
            return type < 0;
        }

        void clear() {
            type = -1;
            strings.assign(1, std::string{});
            index.clear();
            ++generation;
            count = 0;
            bytes = 0;
            ids.clear(); lats.clear(); lons.clear(); timestamps.clear(); changesets.clear();
            versions.clear(); uids.clear(); user_sids.clear(); kv.clear(); visibles.clear();
            objects.clear();
        }
    };

    // Maps one input block's string indexes to the output block's.
    struct StringMap {
        const std::vector<std::string_view>* strings = nullptr;
        std::vector<int64_t> map;
        std::size_t generation = SIZE_MAX;

        void start(const std::vector<std::string_view>& s) {
            strings = &s;
            map.assign(s.size(), -1);
            generation = SIZE_MAX;
        }

        uint32_t operator()(OutBlock& out, uint32_t s) {
            if (generation != out.generation) {
                std::fill(map.begin(), map.end(), -1);
                generation = out.generation;
            }
            if (s >= map.size()) {
                throw std::runtime_error{"string index out of range"};
            }
            if (map[s] < 0) {
                map[s] = out.add_string((*strings)[s]);
            }
            return static_cast<uint32_t>(map[s]);
        }
    };

    static std::string encode(OutBlock& out) {
        std::string block;
        protozero::pbf_writer bw{block};
        {
            protozero::pbf_writer st{bw, 1};
            for (const auto& s : out.strings) {
                st.add_bytes(1, s.data(), s.size());
            }
        }
        if (out.type != t_node) {
            bw.add_message(2, out.objects);
        } else {
            protozero::pbf_writer pg{bw, 2};
            {
                protozero::pbf_writer dw{pg, 2};
                std::vector<i64> d64;
                std::vector<int32_t> d32;
                const auto delta64 = [&](const std::vector<i64>& v) {
                    d64.resize(v.size());
                    i64 last = 0;
                    for (std::size_t i = 0; i < v.size(); ++i) { d64[i] = v[i] - last; last = v[i]; }
                };
                const auto delta32 = [&](const std::vector<int32_t>& v) {
                    d32.resize(v.size());
                    int32_t last = 0;
                    for (std::size_t i = 0; i < v.size(); ++i) { d32[i] = v[i] - last; last = v[i]; }
                };
                delta64(out.ids);
                dw.add_packed_sint64(1, d64.begin(), d64.end());
                if (out.has_info) {
                    protozero::pbf_writer iw{dw, 5};
                    iw.add_packed_int32(1, out.versions.begin(), out.versions.end());
                    delta64(out.timestamps);
                    iw.add_packed_sint64(2, d64.begin(), d64.end());
                    delta64(out.changesets);
                    iw.add_packed_sint64(3, d64.begin(), d64.end());
                    delta32(out.uids);
                    iw.add_packed_sint32(4, d32.begin(), d32.end());
                    delta32(out.user_sids);
                    iw.add_packed_sint32(5, d32.begin(), d32.end());
                    if (out.has_visible) {
                        iw.add_packed_bool(6, out.visibles.begin(), out.visibles.end());
                    }
                }
                delta64(out.lats);
                dw.add_packed_sint64(8, d64.begin(), d64.end());
                delta64(out.lons);
                dw.add_packed_sint64(9, d64.begin(), d64.end());
                if (out.has_kv) {
                    dw.add_packed_int32(10, out.kv.begin(), out.kv.end());
                }
            }
        }
        block += out.settings;
        return block;
    }

    // Flush the output block, if any, as a blob appended to result.
    void flush(OutBlock& out, std::string& result, Worker& w, int level) {
        if (!out.empty()) {
            result += to_blob(encode(out), w, level);
        }
        out.clear();
    }

    // Make out ready for an object of this type and shape, flushing it first
    // if it is full or holds something else.
    void prepare(OutBlock& out, int type, const Block& block, bool has_info, bool has_visible, bool has_kv,
                 std::string& result, Worker& w, int level) {
        if (!out.empty() && (out.type != type || out.settings != block.settings_raw || out.has_info != has_info ||
                             out.has_visible != has_visible || out.has_kv != has_kv ||
                             out.count >= max_objects || out.bytes >= max_bytes)) {
            flush(out, result, w, level);
        }
        if (out.empty()) {
            out.type = type;
            out.settings = block.settings_raw;
            out.has_info = has_info;
            out.has_visible = has_visible;
            out.has_kv = has_kv;
        }
    }

    // A cursor over a packed varint field.
    struct Varints {
        const char* p = nullptr;
        const char* e = nullptr;

        Varints() = default;
        explicit Varints(std::string_view v) noexcept : p(v.data()), e(v.data() + v.size()) {}

        bool done() const noexcept { return p == e; }

        // The one-byte case inline; everything else out of line.
        __attribute__((always_inline)) uint64_t next() {
            if (p != e) {
                const auto b = static_cast<uint8_t>(*p);
                if ((b & 0x80U) == 0) {
                    ++p;
                    return b;
                }
            }
            return next_long();
        }

        __attribute__((noinline)) uint64_t next_long() {
            if (p == e) {
                throw std::runtime_error{"dense node columns of unexpected length"};
            }
            uint64_t v = 0;
            unsigned shift = 0;
            while (p != e && shift < 64) {
                const auto b = static_cast<uint8_t>(*p++);
                v |= static_cast<uint64_t>(b & 0x7FU) << shift;
                if ((b & 0x80U) == 0) {
                    return v;
                }
                shift += 7;
            }
            throw std::runtime_error{"bad varint"};
        }

        __attribute__((always_inline)) i64 next_sint() {
            const auto v = next();
            return static_cast<i64>(v >> 1U) ^ -static_cast<i64>(v & 1U);
        }
    };

    // Add the nodes of a node block that are to be written. All columns
    // are walked together, one node at a time, so each value is decoded
    // once and nothing is buffered.
    void add_nodes(const Block& block, OutBlock& out, StringMap& smap, std::string& result, Worker& w, int level) {
        std::vector<u64> km;
        std::vector<u64> vm;
        m_filter.classify(block.strings, km, vm);
        const u64 type_mask = m_filter.type_mask(t_node);

        for (const auto group : block.groups) {
            protozero::pbf_reader g{group.data(), group.size()};
            if (!g.next()) {
                continue;
            }
            if (g.tag() != 2) {
                throw std::runtime_error{"only dense nodes are supported"};
            }
            const auto dense_view = sv(g.get_view());
            protozero::pbf_reader d{dense_view.data(), dense_view.size()};
            Varints ids;
            Varints lats;
            Varints lons;
            Varints kvs;
            std::string_view info_view;
            bool has_kv = false;
            while (d.next()) {
                switch (d.tag()) {
                    case 1: ids = Varints{sv(d.get_view())}; break;
                    case 5: info_view = sv(d.get_view()); break;
                    case 8: lats = Varints{sv(d.get_view())}; break;
                    case 9: lons = Varints{sv(d.get_view())}; break;
                    case 10: kvs = Varints{sv(d.get_view())}; has_kv = true; break;
                    default: d.skip();
                }
            }

            const bool has_info = !info_view.empty();
            bool has_visible = false;
            Varints versions;
            Varints timestamps;
            Varints changesets;
            Varints uids;
            Varints user_sids;
            Varints visibles;
            if (has_info) {
                bool seen[6] = {};
                protozero::pbf_reader info{info_view.data(), info_view.size()};
                while (info.next()) {
                    const auto tag = info.tag();
                    if (tag < 1 || tag > 6) {
                        info.skip();
                        continue;
                    }
                    const Varints column{sv(info.get_view())};
                    seen[tag - 1] = true;
                    switch (tag) {
                        case 1: versions = column; break;
                        case 2: timestamps = column; break;
                        case 3: changesets = column; break;
                        case 4: uids = column; break;
                        case 5: user_sids = column; break;
                        default: visibles = column; has_visible = true;
                    }
                }
                if (!(seen[0] && seen[1] && seen[2] && seen[3] && seen[4]) && !ids.done()) {
                    throw std::runtime_error{"dense info columns of unexpected length"};
                }
            }

            i64 id = 0;
            i64 lat = 0;
            i64 lon = 0;
            i64 timestamp = 0;
            i64 changeset = 0;
            int32_t uid = 0;
            int32_t user_sid = 0;
            while (!ids.done()) {
                id += ids.next_sint();
                lat += lats.next_sint();
                lon += lons.next_sint();
                int32_t version = 0;
                bool visible = true;
                if (has_info) {
                    version = static_cast<int32_t>(versions.next());
                    timestamp += timestamps.next_sint();
                    changeset += changesets.next_sint();
                    uid += static_cast<int32_t>(uids.next_sint());
                    user_sid += static_cast<int32_t>(user_sids.next_sint());
                    if (has_visible) {
                        visible = visibles.next() != 0;
                    }
                }

                // This node's tags; a node past the end of keys_vals has none.
                bool keep = m_node_ref.get(id);
                const Varints tags = kvs;
                std::size_t values = 0;
                while (!kvs.done()) {
                    const auto k = static_cast<uint32_t>(kvs.next());
                    if (k == 0) {
                        break;
                    }
                    if (kvs.done()) {
                        throw std::runtime_error{"bad keys_vals"};
                    }
                    const auto v = static_cast<uint32_t>(kvs.next());
                    if (k >= km.size() || v >= vm.size()) {
                        throw std::runtime_error{"string index out of range"};
                    }
                    keep = keep || (km[k] & vm[v] & type_mask) != 0;
                    values += 2;
                }
                if (!keep) {
                    continue;
                }

                prepare(out, t_node, block, has_info, has_visible, has_kv, result, w, level);
                out.ids.push_back(id);
                out.lats.push_back(lat);
                out.lons.push_back(lon);
                if (has_kv) {
                    Varints t = tags;
                    for (std::size_t j = 0; j < values; ++j) {
                        out.kv.push_back(static_cast<int32_t>(smap(out, static_cast<uint32_t>(t.next()))));
                    }
                    out.kv.push_back(0);
                }
                if (has_info) {
                    out.versions.push_back(version);
                    out.timestamps.push_back(timestamp);
                    out.changesets.push_back(changeset);
                    out.uids.push_back(uid);
                    out.user_sids.push_back(static_cast<int32_t>(smap(out, static_cast<uint32_t>(user_sid))));
                    if (has_visible) {
                        out.visibles.push_back(visible);
                    }
                }
                out.bytes += 24 + values * 2;
                ++out.count;
            }
            if (!lats.done() || !lons.done() ||
                (has_info && (!versions.done() || !timestamps.done() || !changesets.done() || !uids.done() ||
                              !user_sids.done() || (has_visible && !visibles.done())))) {
                throw std::runtime_error{"dense node columns of unexpected length"};
            }
        }
    }

    // Copy a message, renumbering the string indexes in the given packed
    // fields (and in its Info's user_sid).
    static void copy_renumbered(std::string_view message, protozero::pbf_writer& w, OutBlock& out, StringMap& smap,
                                std::initializer_list<uint32_t> string_fields) {
        protozero::pbf_reader r{message.data(), message.size()};
        std::vector<uint32_t> tmp;
        while (r.next()) {
            const auto tag = r.tag();
            if (std::find(string_fields.begin(), string_fields.end(), tag) != string_fields.end()) {
                tmp.clear();
                for (const auto s : r.get_packed_uint32()) {
                    tmp.push_back(smap(out, s));
                }
                w.add_packed_uint32(tag, tmp.begin(), tmp.end());
                continue;
            }
            if (tag == 4) { // Info
                const auto info = sv(r.get_view());
                protozero::pbf_reader ir{info.data(), info.size()};
                protozero::pbf_writer iw{w, 4};
                while (ir.next()) {
                    if (ir.tag() == 5) {
                        iw.add_uint32(5, smap(out, ir.get_uint32()));
                    } else if (ir.wire_type() == protozero::pbf_wire_type::varint) {
                        iw.add_uint64(ir.tag(), ir.get_uint64());
                    } else {
                        throw std::runtime_error{"unexpected field in Info"};
                    }
                }
                continue;
            }
            switch (r.wire_type()) {
                case protozero::pbf_wire_type::varint: w.add_uint64(tag, r.get_uint64()); break;
                case protozero::pbf_wire_type::length_delimited: { const auto v = r.get_view(); w.add_bytes(tag, v.data(), v.size()); break; }
                case protozero::pbf_wire_type::fixed64: w.add_fixed64(tag, r.get_fixed64()); break;
                case protozero::pbf_wire_type::fixed32: w.add_fixed32(tag, r.get_fixed32()); break;
                default: throw std::runtime_error{"unexpected wire type"};
            }
        }
    }

    // Add the ways or relations of a block that are to be written.
    void add_ways_or_relations(const Block& block, OutBlock& out, StringMap& smap, std::string& result, Worker& w, int level) {
        for (const auto group : block.groups) {
            protozero::pbf_reader g{group.data(), group.size()};
            while (g.next()) {
                const auto tag = g.tag();
                if (tag != 3 && tag != 4) {
                    throw std::runtime_error{"mixed or unsupported block"};
                }
                const auto object = sv(g.get_view());
                protozero::pbf_reader r{object.data(), object.size()};
                if (!r.next(1)) {
                    continue;
                }
                const i64 id = r.get_int64();
                const bool keep = tag == 3 ? (m_way_matched.get(id) || m_way_ref.get(id))
                                           : (m_rel_matched.get(id) || m_rel_ref.get(id));
                if (!keep) {
                    continue;
                }
                const int type = tag == 3 ? t_way : t_relation;
                prepare(out, type, block, false, false, false, result, w, level);
                std::string message;
                {
                    protozero::pbf_writer mw{message};
                    if (tag == 3) {
                        copy_renumbered(object, mw, out, smap, {2, 3});
                    } else {
                        copy_renumbered(object, mw, out, smap, {2, 3, 8});
                    }
                }
                protozero::pbf_writer ow{out.objects};
                ow.add_message(tag, message);
                out.bytes += message.size() + 4;
                ++out.count;
            }
        }
    }

    // Filter input blocks [begin, end) into packed output blobs.
    std::string filter_chunk(std::size_t begin, std::size_t end, Worker& w, int level) {
        std::string result;
        OutBlock out;
        StringMap smap;
        Block block;
        for (std::size_t i = begin; i < end; ++i) {
            decompress(m_in.blob(i, w.raw), w);
            block.parse(w.block);
            if (block.groups.empty()) {
                continue;
            }
            smap.start(block.strings);
            if (group_type(block.groups.front()) == t_node) {
                add_nodes(block, out, smap, result, w, level);
            } else {
                add_ways_or_relations(block, out, smap, result, w, level);
            }
            // The output block refers to strings of this input block, which
            // the next one replaces, so they are copied (add_string) as added.
        }
        flush(out, result, w, level);
        return result;
    }

    static std::string to_blob(const std::string& block, Worker& w, int level) {
        if (!w.compressor) {
            w.compressor = libdeflate_alloc_compressor(level);
        }
        std::string compressed(libdeflate_zlib_compress_bound(w.compressor, block.size()), '\0');
        const auto size = libdeflate_zlib_compress(w.compressor, block.data(), block.size(), compressed.data(), compressed.size());
        compressed.resize(size);

        std::string blob;
        {
            protozero::pbf_writer bw{blob};
            bw.add_int32(2, static_cast<int32_t>(block.size()));
            bw.add_bytes(3, compressed);
        }
        std::string header;
        {
            protozero::pbf_writer hw{header};
            hw.add_string(1, "OSMData");
            hw.add_int32(3, static_cast<int32_t>(blob.size()));
        }
        std::string out;
        out.reserve(4 + header.size() + blob.size());
        const auto hlen = static_cast<uint32_t>(header.size());
        out += static_cast<char>((hlen >> 24U) & 0xffU);
        out += static_cast<char>((hlen >> 16U) & 0xffU);
        out += static_cast<char>((hlen >> 8U) & 0xffU);
        out += static_cast<char>(hlen & 0xffU);
        out += header;
        out += blob;
        return out;
    }

    void write_pass(const std::string& path, const std::string& ways_path, int level) {
        std::size_t ways_after = 0; // the number of chunks before the ways
        log("writing %s", path);
        FILE* out = std::fopen(path.c_str(), "wb");
        if (!out) {
            throw std::runtime_error{"can't open " + path + " for writing"};
        }
        std::vector<char> outbuf(8U << 20U);
        std::setvbuf(out, outbuf.data(), _IOFBF, outbuf.size());
        const auto header = m_in.whole_blob(0);
        std::fwrite(header.data(), 1, header.size(), out);

        std::vector<std::pair<std::size_t, std::size_t>> chunks;
        if (m_ways_written) {
            chunks = make_chunks(1, m_way_start);
            const auto relation_chunks = make_chunks(m_relation_start, m_in.blobs.size());
            ways_after = chunks.size();
            chunks.insert(chunks.end(), relation_chunks.begin(), relation_chunks.end());
        } else if (m_in.sorted) {
            chunks = make_chunks(1, m_way_start);
            for (const auto& c : make_chunks(m_way_start, m_relation_start)) { chunks.push_back(c); }
            for (const auto& c : make_chunks(m_relation_start, m_in.blobs.size())) { chunks.push_back(c); }
        } else {
            chunks = make_chunks(1, m_in.blobs.size());
        }

        std::size_t bytes = header.size();
        std::size_t consumed = 0;
        const auto copy_ways = [&]() {
            FILE* ways = std::fopen(ways_path.c_str(), "rb");
            if (!ways) {
                throw std::runtime_error{"can't open " + ways_path};
            }
            std::vector<char> buffer(8U << 20U);
            std::size_t n = 0;
            while ((n = std::fread(buffer.data(), 1, buffer.size(), ways)) > 0) {
                std::fwrite(buffer.data(), 1, n, out);
                bytes += n;
            }
            std::fclose(ways);
            std::remove(ways_path.c_str());
        };
        ordered_parallel(0, chunks.size(), m_threads, [&](std::size_t c, Worker& w) -> std::string {
            return filter_chunk(chunks[c].first, chunks[c].second, w, level);
        }, [&](const std::string& blobs) {
            if (m_ways_written && consumed++ == ways_after) {
                copy_ways();
            }
            if (!blobs.empty()) {
                std::fwrite(blobs.data(), 1, blobs.size(), out);
                bytes += blobs.size();
            }
        });
        if (m_ways_written && consumed <= ways_after) {
            copy_ways(); // there were no relation blocks
        }
        if (std::fclose(out) != 0) {
            throw std::runtime_error{"write failed"};
        }
        log("wrote %s MB", std::to_string(bytes >> 20U));
    }
};

} // anonymous namespace

int main(int argc, char* argv[]) {
    // Keep large buffers in the heap instead of mapping and unmapping them
    // per block: unmapping makes every other thread flush its TLB.
    mallopt(M_MMAP_THRESHOLD, 256 << 20);
    mallopt(M_TRIM_THRESHOLD, 512 << 20);
    std::string input;
    std::string output;
    Filter filter;
    unsigned threads = std::thread::hardware_concurrency();
    int level = 6;
    bool have_filter = false;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "-v") {
                verbose = true;
            } else if (arg == "-o" && i + 1 < argc) {
                output = argv[++i];
            } else if (arg == "-t" && i + 1 < argc) {
                threads = static_cast<unsigned>(std::stoi(argv[++i]));
            } else if (arg == "-l" && i + 1 < argc) {
                level = std::stoi(argv[++i]);
            } else if (input.empty()) {
                input = arg;
            } else {
                filter.add(arg);
                have_filter = true;
            }
        }
        if (input.empty() || output.empty() || !have_filter) {
            std::fprintf(stderr, "usage: tag-filter [-v] [-t THREADS] [-l LEVEL] INPUT.osm.pbf FILTER... -o OUTPUT.osm.pbf\n"
                                 "  FILTER: [nwr/]key or [nwr/]key=value1,value2,...\n");
            return 2;
        }
        if (threads == 0) {
            threads = 1;
        }

        InputFile in{input};
        {
            Worker w;
            in.sorted = is_sorted_header(in, w);
        }
        log("%s", input + ": " + std::to_string(in.blobs.size() - 1) + " data blocks, " + std::to_string(threads) + " threads");

        TagsFilter tf{in, filter, threads};
        tf.relations_pass();
        const std::string ways_path = output + ".ways.tmp";
        tf.ways_pass(ways_path, level);
        tf.write_pass(output, ways_path, level);
        log("done");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tag-filter: %s\n", e.what());
        return 1;
    }
    return 0;
}
