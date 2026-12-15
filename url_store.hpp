/*
 * UrlStore - append-only, zip-chunked URL store
 *
 * Replaces the RocksDB-backed UrlStateManager.  All crawl state lives in the
 * repository as zipped text chunks:
 *
 *     urls/visited/<seq>.zip   every URL that has been crawled
 *     urls/queue/<seq>.zip     every URL that has been discovered
 *
 * Each zip holds a single `urls.txt` member, one URL per line.
 *
 * Chunks are IMMUTABLE.  Once a chunk is written it is never modified or
 * rewritten, and a run only ever adds new chunks.  That is what keeps the
 * repository cheap: git stores each blob exactly once, so history grows by the
 * genuinely-new data and nothing else.  Rewriting zipped chunks instead would
 * cost ~8.5x more, because git cannot delta already-compressed data.
 *
 * A URL is "pending" when it appears in queue/ but not in visited/.  Nothing
 * is ever deleted to represent progress; visited/ is the record of what has
 * been consumed.
 *
 * Memory: URLs are deduplicated by 64-bit hash, not by storing the strings.
 * The hashes loaded from the chunks are kept in a sorted, bit-packed index
 * (PackedHashIndex) that costs about 5 bytes per URL -- ~2.6 GB for 500M
 * URLs -- and never needs to grow, so there is no rehash spike.  URLs added
 * during a run go into a small open-addressing set on top (HashSet64).
 * Membership is still decided on the full 64-bit hash: at 500M entries the
 * chance of any collision is about 7e-3, and a collision only skips one URL.
 *
 * Loading decompresses and hashes the chunks on every core.
 *
 * Prerequisites (Ubuntu/Debian):
 *   sudo apt-get install libzip-dev
 *
 * Build:
 *   g++ -std=c++23 -O2 -pthread scraper.cpp -lcurl -lzip -o scraper
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <zip.h>

namespace fs = std::filesystem;

// ── 64-bit hash set (open addressing) ────────────────────────────────────────

/// Minimal open-addressing set of 64-bit hashes.
/// Stores hashes rather than URLs so tens of millions of entries stay in RAM.
class HashSet64 {
public:
    HashSet64() { rehash(1 << 16); }

    /// Insert `h`; returns true when it was not already present.
    bool insert(std::uint64_t h) {
        if (h == kEmpty) h = kTombstoneSubstitute;
        if ((size_ + 1) * 10 >= cap_ * 7) rehash(cap_ * 2);   // keep load < 0.7
        std::size_t mask = cap_ - 1;
        std::size_t i = static_cast<std::size_t>(h) & mask;
        while (slots_[i] != kEmpty) {
            if (slots_[i] == h) return false;
            i = (i + 1) & mask;
        }
        slots_[i] = h;
        ++size_;
        return true;
    }

    [[nodiscard]] bool contains(std::uint64_t h) const {
        if (h == kEmpty) h = kTombstoneSubstitute;
        std::size_t mask = cap_ - 1;
        std::size_t i = static_cast<std::size_t>(h) & mask;
        while (slots_[i] != kEmpty) {
            if (slots_[i] == h) return true;
            i = (i + 1) & mask;
        }
        return false;
    }

    [[nodiscard]] std::size_t size() const { return size_; }

    /// Pre-size the table so a known bulk load does not rehash repeatedly.
    void reserve(std::size_t n) {
        std::size_t want = 1;
        while (want * 7 <= n * 10) want <<= 1;
        if (want > cap_) rehash(want);
    }

private:
    static constexpr std::uint64_t kEmpty               = 0;
    static constexpr std::uint64_t kTombstoneSubstitute = 0x9E3779B97F4A7C15ULL;

    void rehash(std::size_t newCap) {
        std::vector<std::uint64_t> old(newCap, kEmpty);
        old.swap(slots_);
        std::size_t oldCap = cap_;
        cap_ = newCap;
        std::size_t mask = cap_ - 1;
        for (std::size_t k = 0; k < oldCap; ++k) {
            std::uint64_t h = old[k];
            if (h == kEmpty) continue;
            std::size_t i = static_cast<std::size_t>(h) & mask;
            while (slots_[i] != kEmpty) i = (i + 1) & mask;
            slots_[i] = h;
        }
    }

    std::vector<std::uint64_t> slots_;
    std::size_t                cap_  = 0;
    std::size_t                size_ = 0;
};

/// HashSet64 uses 0 as its empty-slot marker and stores a hash of 0 as this
/// constant instead.  The other sets below apply the same substitution, so all
/// of them agree on which URLs are equal.
inline constexpr std::uint64_t kZeroHashSubstitute = 0x9E3779B97F4A7C15ULL;

[[nodiscard]] inline std::uint64_t normalizeHash(std::uint64_t h) {
    return h == 0 ? kZeroHashSubstitute : h;
}

/// FNV-1a over the URL bytes, finalised with a splitmix64 avalanche so that
/// similar URLs (which share long prefixes) land far apart in the table.
[[nodiscard]] inline std::uint64_t hashUrl(std::string_view s) {
    std::uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27; h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h;
}

// ── Memory-mapped growable array ─────────────────────────────────────────────

/// A growable array of trivially copyable values backed directly by an
/// anonymous mapping and grown with mremap().
///
/// Unlike std::vector it never copies on growth, unused capacity costs no
/// physical memory (pages are only committed once written), and freeing it
/// returns the memory to the OS immediately.  That keeps the peak memory of a
/// load predictable: the raw hashes are released part by part while the packed
/// index is built.  Fresh elements read as zero.
template <typename T>
class MappedArray {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    MappedArray() = default;
    explicit MappedArray(std::size_t n) { resize(n); }
    ~MappedArray() { reset(); }

    MappedArray(const MappedArray&)            = delete;
    MappedArray& operator=(const MappedArray&) = delete;
    MappedArray(MappedArray&& o) noexcept
        : data_(std::exchange(o.data_, nullptr)),
          size_(std::exchange(o.size_, 0)),
          cap_(std::exchange(o.cap_, 0)) {}
    MappedArray& operator=(MappedArray&& o) noexcept {
        if (this != &o) {
            reset();
            data_ = std::exchange(o.data_, nullptr);
            size_ = std::exchange(o.size_, 0);
            cap_  = std::exchange(o.cap_, 0);
        }
        return *this;
    }

    void push_back(const T& v) {
        if (size_ == cap_) grow(size_ + 1);
        data_[size_++] = v;
    }
    /// Grow to `n` elements.  Only ever used to grow a fresh array, so the new
    /// elements are zero.
    void resize(std::size_t n) {
        if (n > cap_) grow(n);
        size_ = n;
    }
    void reset() {
        if (data_) ::munmap(data_, bytesFor(cap_));
        data_ = nullptr;
        size_ = cap_ = 0;
    }

    [[nodiscard]] T*          data()        { return data_; }
    [[nodiscard]] const T*    data()  const { return data_; }
    [[nodiscard]] std::size_t size()  const { return size_; }
    [[nodiscard]] T*          begin()       { return data_; }
    [[nodiscard]] T*          end()         { return data_ + size_; }
    T&       operator[](std::size_t i)       { return data_[i]; }
    const T& operator[](std::size_t i) const { return data_[i]; }

private:
    static std::size_t bytesFor(std::size_t n) {
        constexpr std::size_t kPage = 4096;
        return (n * sizeof(T) + kPage - 1) & ~(kPage - 1);
    }

    void grow(std::size_t need) {
        std::size_t want  = std::max(need, cap_ * 2);
        std::size_t bytes = bytesFor(std::max<std::size_t>(want, 1));
        void* p = data_
            ? ::mremap(data_, bytesFor(cap_), bytes, MREMAP_MAYMOVE)
            : ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) throw std::bad_alloc();
        data_ = static_cast<T*>(p);
        cap_  = bytes / sizeof(T);
    }

    T*          data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t cap_  = 0;
};

// ── Parallel loop ────────────────────────────────────────────────────────────

/// Run fn(worker, i) for every i in [0, n) on up to `threads` threads, handing
/// out indices in increasing order.  The first exception is rethrown.
template <typename F>
inline void parallelFor(std::size_t n, unsigned threads, F&& fn) {
    if (n == 0) return;
    threads = static_cast<unsigned>(std::clamp<std::size_t>(threads, 1, n));
    std::atomic<std::size_t> next{0};
    std::atomic<bool>        failed{false};
    std::exception_ptr       error;
    std::mutex               errorMu;

    auto body = [&](unsigned worker) {
        try {
            for (;;) {
                if (failed.load(std::memory_order_relaxed)) return;
                const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= n) return;
                fn(worker, i);
            }
        } catch (...) {
            std::lock_guard lk(errorMu);
            if (!error) error = std::current_exception();
            failed = true;
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (unsigned w = 1; w < threads; ++w) {
        try {
            pool.emplace_back(body, w);
        } catch (...) {
            // Out of threads (or memory for one): the workers already running
            // share the work, rather than std::terminate on unwinding them.
            break;
        }
    }
    body(0);
    for (auto& t : pool) t.join();
    if (error) std::rethrow_exception(error);
}

// ── Packed, sorted index of 64-bit hashes ────────────────────────────────────

/// Immutable set of 64-bit hashes, sorted and bit-packed.
///
/// Hashes are split by their top bits into 64 parts, and each part into
/// buckets by the next `subBits_` bits.  Only the remaining low bits are
/// stored (5 bytes each at ~500M entries); a lookup jumps to its bucket
/// through an offset table and binary-searches ~32 entries.  Every bit of the
/// hash takes part in the comparison, so this is exactly a set of 64-bit
/// values -- just a far more compact one than an open-addressing table, which
/// needs >11 bytes per entry plus a transient 1.5x spike whenever it grows.
class PackedHashIndex {
public:
    static constexpr unsigned    kPartBits = 6;
    static constexpr std::size_t kParts    = std::size_t{1} << kPartBits;

    [[nodiscard]] std::size_t size() const { return size_; }

    [[nodiscard]] bool contains(std::uint64_t h) const {
        const Part& p = parts_[h >> (64 - kPartBits)];
        if (p.count == 0) return false;
        const std::uint64_t sub = (h >> storedBits_) & subMask_;
        const std::uint64_t v   = h & storedMask_;
        std::uint32_t lo = p.offsets[sub];
        std::uint32_t hi = p.offsets[sub + 1];
        while (lo < hi) {
            const std::uint32_t mid = lo + (hi - lo) / 2;
            const std::uint64_t e   = entry(p, mid);
            if (e < v)      lo = mid + 1;
            else if (v < e) hi = mid;
            else            return true;
        }
        return false;
    }

    /// Visit every hash in part `part`, in ascending order.
    template <typename F>
    void forEachInPart(std::size_t part, F&& fn) const {
        const Part& p = parts_[part];
        if (p.count == 0) return;
        const std::uint64_t top = static_cast<std::uint64_t>(part) << (64 - kPartBits);
        for (std::uint64_t sub = 0; sub <= subMask_; ++sub)
            for (std::uint32_t i = p.offsets[sub]; i < p.offsets[sub + 1]; ++i)
                fn(top | (sub << storedBits_) | entry(p, i));
    }

    [[nodiscard]] std::size_t partSize(std::size_t part) const { return parts_[part].count; }

private:
    friend class HashIndexBuilder;

    struct Part {
        MappedArray<std::uint32_t> offsets;   // 2^subBits_ + 1 bucket starts
        MappedArray<unsigned char> bytes;     // count * entryBytes_ (+8 padding)
        std::size_t                count = 0;
    };

    [[nodiscard]] std::uint64_t entry(const Part& p, std::size_t i) const {
        std::uint64_t v;   // little-endian: the entry is the low entryBytes_ bytes
        std::memcpy(&v, p.bytes.data() + i * entryBytes_, sizeof v);
        return v & storedMask_;
    }

    std::array<Part, kParts> parts_{};
    unsigned      subBits_    = 0;
    unsigned      storedBits_ = 64 - kPartBits;
    unsigned      entryBytes_ = 8;
    std::uint64_t subMask_    = 0;
    std::uint64_t storedMask_ = (std::uint64_t{1} << (64 - kPartBits)) - 1;
    std::size_t   size_       = 0;
};

static_assert(std::endian::native == std::endian::little,
              "PackedHashIndex stores entries as little-endian byte slices");

/// Collects hashes from several threads and turns them into a PackedHashIndex.
///
/// Each loader thread owns one Sink, so adding needs no locking.  Raw hashes
/// cost 8 bytes each until build(), which sorts and packs one part at a time
/// and releases that part's raw hashes as it goes.
class HashIndexBuilder {
public:
    class Sink {
    public:
        void add(std::uint64_t h) {
            parts_[h >> (64 - PackedHashIndex::kPartBits)].push_back(h);
        }

    private:
        friend class HashIndexBuilder;
        std::array<MappedArray<std::uint64_t>, PackedHashIndex::kParts> parts_;
    };

    explicit HashIndexBuilder(std::size_t sinks) : sinks_(std::max<std::size_t>(sinks, 1)) {}

    Sink& sink(std::size_t i) { return sinks_[i]; }

    /// Build the index from everything added, plus every hash in `include`.
    PackedHashIndex build(unsigned threads, const PackedHashIndex* include = nullptr) {
        constexpr unsigned kPartBits   = PackedHashIndex::kPartBits;
        constexpr unsigned kMaxSubBits = 22;

        std::size_t raw = include ? include->size() : 0;
        for (auto& s : sinks_)
            for (auto& p : s.parts_) raw += p.size();

        // Choose the bucket count for ~32 entries per bucket.
        unsigned subBits = 0;
        while (subBits < kMaxSubBits && (raw >> (kPartBits + 5 + subBits + 1)) != 0) ++subBits;

        PackedHashIndex idx;
        idx.subBits_    = subBits;
        idx.storedBits_ = 64 - kPartBits - subBits;
        idx.entryBytes_ = (idx.storedBits_ + 7) / 8;
        idx.subMask_    = (std::uint64_t{1} << subBits) - 1;
        idx.storedMask_ = (std::uint64_t{1} << idx.storedBits_) - 1;
        const std::size_t buckets = std::size_t{1} << subBits;

        parallelFor(PackedHashIndex::kParts, threads, [&](unsigned, std::size_t part) {
            std::size_t n = include ? include->partSize(part) : 0;
            for (auto& s : sinks_) n += s.parts_[part].size();

            MappedArray<std::uint64_t> all(n);
            std::size_t at = 0;
            for (auto& s : sinks_) {
                auto& src = s.parts_[part];
                if (src.size()) std::memcpy(all.data() + at, src.data(), src.size() * sizeof(std::uint64_t));
                at += src.size();
                src.reset();
            }
            if (include) include->forEachInPart(part, [&](std::uint64_t h) { all[at++] = h; });

            std::sort(all.begin(), all.end());
            const std::size_t m = static_cast<std::size_t>(std::unique(all.begin(), all.end()) - all.begin());
            if (m > UINT32_MAX) throw std::length_error("PackedHashIndex part too large");

            PackedHashIndex::Part& out = idx.parts_[part];
            out.count = m;
            if (m == 0) return;
            out.offsets = MappedArray<std::uint32_t>(buckets + 1);
            out.bytes   = MappedArray<unsigned char>(m * idx.entryBytes_ + 8);
            for (std::size_t i = 0; i < m; ++i) {
                const std::uint64_t h = all[i];
                ++out.offsets[((h >> idx.storedBits_) & idx.subMask_) + 1];
                const std::uint64_t v = h & idx.storedMask_;
                std::memcpy(out.bytes.data() + i * idx.entryBytes_, &v, idx.entryBytes_);
            }
            for (std::size_t b = 0; b < buckets; ++b) out.offsets[b + 1] += out.offsets[b];
        });

        for (const auto& p : idx.parts_) idx.size_ += p.count;
        return idx;
    }

private:
    std::vector<Sink> sinks_;
};

/// The set used by UrlStore: an immutable PackedHashIndex holding everything
/// loaded from the chunks, plus a HashSet64 for what this run adds.
class UrlHashSet {
public:
    /// Insert `h`; returns true when it was not already present.
    bool insert(std::uint64_t h) {
        h = normalizeHash(h);
        if (base_.contains(h)) return false;
        return added_.insert(h);
    }
    [[nodiscard]] bool contains(std::uint64_t h) const {
        h = normalizeHash(h);
        return base_.contains(h) || added_.contains(h);
    }
    [[nodiscard]] std::size_t size() const { return base_.size() + added_.size(); }

    void setBase(PackedHashIndex&& base) { base_ = std::move(base); }
    [[nodiscard]] const PackedHashIndex& base() const { return base_; }

private:
    PackedHashIndex base_;
    HashSet64       added_;
};

// ── Zip chunk I/O ────────────────────────────────────────────────────────────

/// Every chunk stores its URLs in a single member with this name.
inline constexpr const char* kMemberName = "urls.txt";

namespace detail {
struct ZipArchiveCloser { void operator()(zip_t* z)      const { zip_discard(z); } };
struct ZipFileCloser    { void operator()(zip_file_t* f) const { zip_fclose(f); } };
}  // namespace detail

/// Call fn(std::string_view) for every line of the `urls.txt` member of a zip
/// chunk, without allocating per line.  Empty lines are skipped.  `fn` may
/// return bool; returning false stops reading.  Returns false if a read error
/// cut the chunk short (it is logged; the lines before it were delivered).
///
/// No CR stripping: URLs are exact byte keys and a few genuinely end with CR.
/// Removing it would silently merge them onto the URL without it.  Chunks are
/// always written with plain \n.
template <typename F>
inline bool forEachLineInZip(const fs::path& path, F&& fn) {
    int err = 0;
    std::unique_ptr<zip_t, detail::ZipArchiveCloser> z(zip_open(path.c_str(), ZIP_RDONLY, &err));
    if (!z) throw std::runtime_error("cannot open zip: " + path.string());

    std::unique_ptr<zip_file_t, detail::ZipFileCloser> f(zip_fopen(z.get(), kMemberName, 0));
    if (!f) throw std::runtime_error("zip has no " + std::string(kMemberName) + ": " + path.string());

    auto emit = [&](std::string_view line) -> bool {
        if constexpr (std::is_same_v<std::invoke_result_t<F&, std::string_view>, bool>)
            return fn(line);
        else {
            fn(line);
            return true;
        }
    };

    std::vector<char> buf(std::size_t{4} << 20);
    std::size_t carry = 0;   // bytes of an unfinished line at the front of buf
    bool complete = true;
    for (;;) {
        if (carry == buf.size()) buf.resize(buf.size() * 2);   // one very long line
        const zip_int64_t n = zip_fread(f.get(), buf.data() + carry, buf.size() - carry);
        if (n < 0) {
            std::cerr << "Warning: read error in " << path.string() << ": "
                      << zip_file_strerror(f.get()) << " (rest of chunk skipped)\n";
            complete = false;
            break;
        }
        if (n == 0) break;

        const char*       p     = buf.data();
        const std::size_t len   = carry + static_cast<std::size_t>(n);
        std::size_t       start = 0;
        while (start < len) {
            const void* nl = std::memchr(p + start, '\n', len - start);
            if (!nl) break;
            const std::size_t end = static_cast<std::size_t>(static_cast<const char*>(nl) - p);
            if (end > start && !emit(std::string_view(p + start, end - start))) return true;
            start = end + 1;
        }
        carry = len - start;
        if (carry && start) std::memmove(buf.data(), buf.data() + start, carry);
    }
    if (carry) emit(std::string_view(buf.data(), carry));
    return complete;
}

/// Read every line of the `urls.txt` member of a zip chunk.
inline void readZipChunk(const fs::path& path,
                         const std::function<void(std::string&&)>& fn) {
    forEachLineInZip(path, [&](std::string_view line) { fn(std::string(line)); });
}

/// Write `urls` as a new zip chunk containing a single `urls.txt` member.
inline void writeZipChunk(const fs::path& path, const std::vector<std::string>& urls) {
    std::size_t total = 0;
    for (const auto& u : urls) total += u.size() + 1;

    fs::create_directories(path.parent_path());
    int err = 0;
    zip_t* z = zip_open(path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (!z) throw std::runtime_error("cannot create zip: " + path.string());

    // The source must outlive zip_close(), so hand libzip a buffer it owns.
    char* owned = static_cast<char*>(std::malloc(total ? total : 1));
    if (!owned) { zip_discard(z); throw std::runtime_error("out of memory writing chunk"); }
    char* w = owned;
    for (const auto& u : urls) {
        std::memcpy(w, u.data(), u.size());
        w += u.size();
        *w++ = '\n';
    }

    zip_source_t* src = zip_source_buffer(z, owned, total, 1 /* libzip frees */);
    if (!src) { std::free(owned); zip_discard(z); throw std::runtime_error("zip_source_buffer failed"); }

    if (zip_file_add(z, kMemberName, src, ZIP_FL_OVERWRITE) < 0) {
        zip_source_free(src);
        zip_discard(z);
        throw std::runtime_error("zip_file_add failed: " + path.string());
    }
    zip_set_file_compression(z, 0, ZIP_CM_DEFLATE, 9);

    if (zip_close(z) < 0) {
        std::string msg = zip_strerror(z);
        zip_discard(z);
        throw std::runtime_error("zip_close failed: " + path.string() + ": " + msg);
    }
}

// ── UrlStore ─────────────────────────────────────────────────────────────────

class UrlStore {
public:
    /// Open the store rooted at `root` (typically "urls") and load every
    /// committed chunk into the in-memory dedup tables.  `loadThreads` = 0
    /// uses every core.
    explicit UrlStore(fs::path root, std::size_t chunkTargetBytes = 90u * 1024 * 1024,
                      unsigned loadThreads = 0)
        : root_(std::move(root)), chunkTarget_(chunkTargetBytes) {
        visitedDir_ = root_ / "visited";
        queueDir_   = root_ / "queue";
        load(loadThreads ? loadThreads : std::max(1u, std::thread::hardware_concurrency()));
    }

    UrlStore(const UrlStore&)            = delete;
    UrlStore& operator=(const UrlStore&) = delete;

    /// Record `url` as discovered.  Returns true when it was not already known,
    /// in which case it is queued for a future run (or this one).
    bool addDiscovered(const std::string& url) {
        if (!known_.insert(hashUrl(url))) return false;
        newQueue_.push_back(url);
        newQueueBytes_ += url.size() + 1;
        return true;
    }

    /// Record `url` as crawled.
    void markVisited(const std::string& url) {
        std::uint64_t h = hashUrl(url);
        known_.insert(h);
        if (!visited_.insert(h)) return;
        newVisited_.push_back(url);
        newVisitedBytes_ += url.size() + 1;
    }

    [[nodiscard]] bool isVisited(const std::string& url) const {
        return visited_.contains(hashUrl(url));
    }
    [[nodiscard]] bool isKnown(const std::string& url) const {
        return known_.contains(hashUrl(url));
    }

    /// Stream every pending URL (present in queue/ but not yet crawled),
    /// oldest chunk first.  `fn` returns false to stop early.
    /// Chunks are read one at a time so the full frontier never sits in RAM.
    /// Chunks that had nothing pending when the store was loaded are skipped
    /// without reading them: crawling only ever removes pending URLs.
    void forEachPending(const std::function<bool(const std::string&)>& fn) const {
        std::string url;
        for (std::size_t i = 0; i < queueChunks_.size(); ++i) {
            if (!queueHasPending_[i]) continue;
            bool keepGoing = true;
            forEachLineInZip(queueChunks_[i], [&](std::string_view line) {
                if (visited_.contains(hashUrl(line))) return true;
                url.assign(line);
                keepGoing = fn(url);
                return keepGoing;
            });
            if (!keepGoing) return;
        }
    }

    /// Write everything accumulated this run as brand-new chunks.
    /// Existing chunks are never touched.
    void flush() {
        writePending(newVisited_, visitedDir_, nextVisitedSeq_);
        writePending(newQueue_,   queueDir_,   nextQueueSeq_);
        newVisited_.clear();      newVisitedBytes_ = 0;
        newQueue_.clear();        newQueueBytes_   = 0;
    }

    [[nodiscard]] std::size_t visitedCount()  const { return visited_.size(); }
    [[nodiscard]] std::size_t knownCount()    const { return known_.size(); }
    /// Discovered but not yet crawled.
    [[nodiscard]] std::size_t pendingCount()  const { return known_.size() - visited_.size(); }
    [[nodiscard]] std::size_t newQueuedThisRun()  const { return newQueue_.size(); }
    /// URLs discovered this run and not yet written.  Used to prime the work
    /// queue, since forEachPending only sees chunks already on disk.
    [[nodiscard]] const std::vector<std::string>& newlyQueued() const { return newQueue_; }
    [[nodiscard]] std::size_t newVisitedThisRun() const { return newVisited_.size(); }
    /// Queue chunks forEachPending will actually read.
    [[nodiscard]] std::size_t queueChunksWithPending() const {
        return static_cast<std::size_t>(std::count(queueHasPending_.begin(), queueHasPending_.end(), 1));
    }

private:
    void load(unsigned threads) {
        queueChunks_   = sortedChunks(queueDir_);
        auto visChunks = sortedChunks(visitedDir_);

        // 1. visited/ first, so the queue pass can tell what is still pending.
        {
            HashIndexBuilder b(threads);
            parallelFor(visChunks.size(), threads, [&](unsigned t, std::size_t i) {
                auto& sink = b.sink(t);
                forEachLineInZip(visChunks[i], [&](std::string_view url) {
                    sink.add(normalizeHash(hashUrl(url)));
                });
            });
            visited_.setBase(b.build(threads));
        }

        // 2. queue/.  Every URL is known; visited URLs are known too, even in
        //    the unlikely case that they are missing from queue/.
        {
            HashIndexBuilder b(threads);
            queueHasPending_.assign(queueChunks_.size(), 0);
            const PackedHashIndex& visited = visited_.base();
            parallelFor(queueChunks_.size(), threads, [&](unsigned t, std::size_t i) {
                auto& sink = b.sink(t);
                bool pending = false;   // one pending URL is enough to know
                const bool complete = forEachLineInZip(queueChunks_[i], [&](std::string_view url) {
                    const std::uint64_t h = normalizeHash(hashUrl(url));
                    sink.add(h);
                    if (!pending && !visited.contains(h)) pending = true;
                });
                // Only a complete read can prove a chunk has nothing pending.
                queueHasPending_[i] = pending || !complete;
            });
            known_.setBase(b.build(threads, &visited));
        }

        nextVisitedSeq_ = nextSeqAfter(visChunks);
        nextQueueSeq_   = nextSeqAfter(queueChunks_);
    }

    /// Chunk files in `dir`, ordered by their numeric name so replay is stable.
    static std::vector<fs::path> sortedChunks(const fs::path& dir) {
        std::vector<fs::path> out;
        if (!fs::exists(dir)) return out;
        for (const auto& e : fs::directory_iterator(dir))
            if (e.is_regular_file() && e.path().extension() == ".zip")
                out.push_back(e.path());
        std::sort(out.begin(), out.end(), [](const fs::path& a, const fs::path& b) {
            return a.filename().string() < b.filename().string();
        });
        return out;
    }

    /// Sequence number for the next new chunk: one past the highest existing
    /// one.  With contiguous names that equals the chunk count; if a number is
    /// ever missing, this still never reuses (and so overwrites) a name.
    static std::size_t nextSeqAfter(const std::vector<fs::path>& chunks) {
        std::size_t next = chunks.size();
        for (const auto& c : chunks) {
            const std::string stem = c.stem().string();
            const bool numeric = !stem.empty() && stem.size() <= 18 &&
                std::all_of(stem.begin(), stem.end(),
                            [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
            if (numeric) next = std::max<std::size_t>(next, std::stoull(stem) + 1);
        }
        return next;
    }

    /// Split `urls` across as many new chunks as the size target requires.
    /// Chunk names are zero-padded so lexical order matches creation order.
    void writePending(const std::vector<std::string>& urls, const fs::path& dir, std::size_t& seq) {
        if (urls.empty()) return;

        std::vector<std::string> batch;
        std::size_t bytes = 0;
        auto emit = [&] {
            if (batch.empty()) return;
            char name[32];
            std::snprintf(name, sizeof(name), "%06zu.zip", seq++);
            writeZipChunk(dir / name, batch);
            batch.clear();
            bytes = 0;
        };
        for (const auto& u : urls) {
            batch.push_back(u);
            bytes += u.size() + 1;
            if (bytes >= chunkTarget_) emit();
        }
        emit();
    }

    fs::path    root_, visitedDir_, queueDir_;
    std::size_t chunkTarget_;

    UrlHashSet  known_;      // every URL ever seen (visited ∪ queued)
    UrlHashSet  visited_;    // crawled only

    std::vector<fs::path>    queueChunks_;
    // Per queue chunk: did it hold a pending URL at load time?  (Bytes, not
    // vector<bool>: loader threads write neighbouring entries concurrently.)
    std::vector<unsigned char> queueHasPending_;
    std::vector<std::string> newVisited_, newQueue_;
    std::size_t newVisitedBytes_ = 0, newQueueBytes_ = 0;
    std::size_t nextVisitedSeq_  = 0, nextQueueSeq_  = 0;
};
