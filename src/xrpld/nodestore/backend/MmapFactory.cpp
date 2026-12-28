//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 Ripple Labs Inc.

    Permission to use, copy, modify, and/or distribute this software for any
    purpose  with  or without fee is hereby granted, provided that the above
    copyright notice and this permission notice appear in all copies.

    THE  SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
    WITH  REGARD  TO  THIS  SOFTWARE  INCLUDING  ALL  IMPLIED  WARRANTIES  OF
    MERCHANTABILITY  AND  FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
    ANY  SPECIAL ,  DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
    WHATSOEVER  RESULTING  FROM  LOSS  OF USE, DATA OR PROFITS, WHETHER IN AN
    ACTION  OF  CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
    OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
*/
//==============================================================================

// The "mmap" node store backend.
//
// Storage and recall are handed to the kernel: both files are memory mapped
// and the page cache is the only cache. A fetch that hits memory makes no
// system call and takes no lock.
//
// Files, inside the backend's `path` directory:
//
//   mmap.dat   Append-only log of records. Mapped in fixed-size segments as
//              it grows; a record never straddles a segment. Space is
//              preallocated ahead of the write position so that running out
//              of disk is reported as an error from store() instead of as
//              SIGBUS on a hole.
//
//                record := key[32] size:u32 reserved:u32 check:u64 payload
//                          (padded to 8 bytes; payload is the nodestore codec
//                          output, check is a salted XXH3 of the payload)
//
//   mmap.idx   Two 4 KiB superblocks (written alternately, each carries a
//              sequence number and a checksum) followed by open-addressing
//              hash tables of 16-byte slots:
//
//                slot := tag:u64 ref:u64
//
//              tag is the salted XXH3 of the key, ref is the byte offset of
//              the record in mmap.dat (0 = empty). The file is sparse: when
//              the live table passes half full a table of twice the size is
//              built further along the file, and the old table's range is
//              hole-punched once a superblock naming the new one is durable.
//
// Invariants this design leans on:
//
//   * Node objects are content addressed and immutable, so a slot goes from
//     empty to filled exactly once and a record is never rewritten. Readers
//     need no lock: they see a slot only after its record is complete.
//
//   * Every record is self-verifying (key + checksum) and every reference is
//     bounds checked, so a slot that points at garbage reads as "not there".
//     The kernel may write index and data pages in any order; nothing has to
//     be logged or replayed to make the store safe to read.
//
//   * A commit syncs the data, then the index table, then writes a superblock
//     recording how far the data is durable. After an unclean shutdown, open()
//     makes one pass over the index and checks the slots that point past that
//     mark: records that are whole are kept, the rest are retired, and
//     writing resumes after the last one kept. Space is never written unless
//     a durable superblock already covers it, so no slot can point outside
//     the file.
//
// Threading: fetch() is lock free. store() serializes on one mutex for the
// probe + append + publish. One maintenance thread per backend preallocates
// space, grows the index incrementally (writers keep running), and commits.

#include <xrpld/nodestore/Factory.h>
#include <xrpld/nodestore/Manager.h>
#include <xrpld/nodestore/detail/DecodedBlob.h>
#include <xrpld/nodestore/detail/EncodedBlob.h>
#include <xrpld/nodestore/detail/codec.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/basics/scope.h>
#include <xrpl/beast/core/CurrentThreadName.h>

#if defined(__linux__) || defined(__APPLE__)

#include <boost/filesystem.hpp>

#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ripple {
namespace NodeStore {

namespace {

static_assert(
    std::endian::native == std::endian::little,
    "the mmap node store's on-disk format is little endian");

constexpr std::uint64_t kPage = 4096;
constexpr std::uint64_t kMiB = 1024 * 1024;

// mmap.dat: one header page, then records.
constexpr std::uint64_t kDataStart = kPage;
// mmap.idx: two superblock pages, then tables on 1 MiB boundaries.
constexpr std::uint64_t kIdxAlign = kMiB;

constexpr std::uint64_t kSlotBytes = 16;
// A slot whose record was lost in a crash. Never a valid reference (records
// are 8-byte aligned), so lookups step over it like any other mismatch.
constexpr std::uint64_t kDeadRef = 1;
constexpr std::uint64_t kMinSlots = 1024;
constexpr std::uint64_t kDefaultSlots = 65536;

// Data preallocation runs this far ahead of the write position, scaled to
// the size of the store so that small stores stay small.
constexpr std::uint64_t kMinChunk = kMiB;
constexpr std::uint64_t kMaxChunk = 64 * kMiB;

// The segment table is a flat array of pointers; 16384 one-GiB segments
// is 16 TiB, which is also the largest file ext4 can hold.
constexpr std::size_t kMaxSegments = 16384;

constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kFlagClean = 1;
constexpr char kDatMagic[8] = {'X', 'A', 'H', 'M', 'M', 'D', 'A', 'T'};
constexpr char kIdxMagic[8] = {'X', 'A', 'H', 'M', 'M', 'I', 'D', 'X'};

struct DatHeader
{
    char magic[8];
    std::uint32_t version;
    std::uint32_t keyBytes;
    std::uint64_t uid;
    std::uint64_t salt;
    std::uint32_t segShift;
    std::uint32_t reserved;
};
static_assert(sizeof(DatHeader) == 40);

struct Super
{
    char magic[8];
    std::uint32_t version;
    std::uint32_t flags;
    std::uint64_t seq;
    std::uint64_t uid;
    std::uint64_t salt;
    std::uint32_t keyBytes;
    std::uint32_t segShift;
    std::uint64_t tableOff;    // file offset of the live table
    std::uint64_t tableSlots;  // its size in slots (a power of two)
    std::uint64_t tail;        // records below this offset are durable
    std::uint64_t allocEnd;    // nothing is ever written at or past this
    std::uint64_t count;       // filled slots in the live table
    std::uint64_t check;       // XXH3 of everything above
};
static_assert(sizeof(Super) == 96);

struct RecHdr
{
    std::uint8_t key[32];
    std::uint32_t size;
    std::uint32_t reserved;
    std::uint64_t check;
};
static_assert(sizeof(RecHdr) == 48);

constexpr std::uint64_t
alignUp(std::uint64_t v, std::uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

[[noreturn]] void
throwErrno(std::string const& what, int err = errno)
{
    Throw<std::runtime_error>(
        "mmap nodestore: " + what + ": " + std::strerror(err));
}

void
pwriteAll(int fd, void const* buf, std::size_t len, std::uint64_t off)
{
    auto p = static_cast<std::uint8_t const*>(buf);
    while (len > 0)
    {
        auto const n = ::pwrite(fd, p, len, static_cast<off_t>(off));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            throwErrno("pwrite");
        }
        p += n;
        off += n;
        len -= n;
    }
}

// Returns false on a short read (the range is past the end of the file).
bool
preadAll(int fd, void* buf, std::size_t len, std::uint64_t off)
{
    auto p = static_cast<std::uint8_t*>(buf);
    while (len > 0)
    {
        auto const n = ::pread(fd, p, len, static_cast<off_t>(off));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            throwErrno("pread");
        }
        if (n == 0)
            return false;
        p += n;
        off += n;
        len -= n;
    }
    return true;
}

void
syncFd(int fd)
{
#if defined(__linux__)
    while (::fdatasync(fd) != 0)
#else
    while (::fsync(fd) != 0)
#endif
    {
        if (errno != EINTR)
            throwErrno("fsync");
    }
}

std::uint64_t
fileSize(int fd)
{
    struct stat st;
    if (::fstat(fd, &st) != 0)
        throwErrno("fstat");
    return static_cast<std::uint64_t>(st.st_size);
}

void
syncDirectory(std::string const& dir)
{
    int const fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    ::fsync(fd);
    ::close(fd);
}

std::uint64_t
random64()
{
    std::random_device rd;
    return (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
}

// One generation of the index. Slots are two 64-bit words: tag, ref.
struct Table
{
    std::uint64_t* words = nullptr;
    std::uint64_t nslots = 0;
    unsigned shift = 0;
    std::uint64_t fileOff = 0;
    std::uint64_t bytes = 0;
    bool punched = false;

    std::uint64_t
    home(std::uint64_t hash) const
    {
        // The top bits: doubling the table keeps entries in the same
        // relative order, so a rebuild sweeps both tables front to back.
        return hash >> shift;
    }

    std::uint64_t
    next(std::uint64_t i) const
    {
        return (i + 1) & (nslots - 1);
    }

    std::uint64_t
    tag(std::uint64_t i) const
    {
        return __atomic_load_n(&words[2 * i], __ATOMIC_RELAXED);
    }

    std::uint64_t
    ref(std::uint64_t i) const
    {
        return __atomic_load_n(&words[2 * i + 1], __ATOMIC_ACQUIRE);
    }

    // The ref is written last: a reader that sees it also sees the tag and
    // the record it points to.
    void
    publish(std::uint64_t i, std::uint64_t tag, std::uint64_t ref)
    {
        __atomic_store_n(&words[2 * i], tag, __ATOMIC_RELAXED);
        __atomic_store_n(&words[2 * i + 1], ref, __ATOMIC_RELEASE);
    }

    // Put an entry in the first free slot at or after its home.
    void
    place(std::uint64_t tag, std::uint64_t ref)
    {
        auto i = home(tag);
        while (this->ref(i) != 0)
            i = next(i);
        publish(i, tag, ref);
    }
};

}  // namespace

//------------------------------------------------------------------------------

class MmapBackend : public Backend
{
    beast::Journal const j_;
    std::size_t const keyBytes_;
    std::string const name_;
    Scheduler& scheduler_;
    std::chrono::milliseconds const syncInterval_;
    std::uint64_t const initialSlots_;
    unsigned const configuredSegShift_;

    std::atomic<bool> deletePath_{false};
    std::atomic<bool> open_{false};

    int datFd_ = -1;
    int idxFd_ = -1;
    // A second descriptor on mmap.idx, opened O_DSYNC: a superblock write
    // through it is durable on return without flushing unrelated pages.
    int superFd_ = -1;

    std::uint64_t salt_ = 0;
    unsigned segShift_ = 0;
    std::uint64_t segSize_ = 0;
    std::uint64_t segMask_ = 0;
    std::uint64_t maxPayload_ = 0;

    // Data log. segs_[n] maps bytes [n * segSize_, (n + 1) * segSize_).
    std::unique_ptr<std::atomic<std::uint8_t*>[]> segs_;
    std::size_t mappedSegs_ = 0;              // metaMutex_
    std::atomic<std::uint64_t> tail_{0};      // written under writeMutex_
    std::atomic<std::uint64_t> allocEnd_{0};  // written under metaMutex_

    // Index. writeMutex_ guards everything that changes it.
    std::mutex writeMutex_;
    std::condition_variable writeCv_;
    std::atomic<Table*> table_{nullptr};
    std::vector<std::unique_ptr<Table>> tables_;
    std::vector<Table*> retired_;
    // for_each() calls in progress. Retired tables are not punched meanwhile.
    std::size_t walkers_ = 0;
    std::uint64_t count_ = 0;
    struct Rebuild
    {
        Table* to;
        std::uint64_t cursor;
    };
    std::optional<Rebuild> rebuild_;
    std::string growError_;

    // commitMutex_ serializes whole commits, which can take as long as an
    // fsync takes. metaMutex_ guards the superblock and the growth of both
    // files, and is only ever held briefly. Lock order: commitMutex_, then
    // metaMutex_, then writeMutex_.
    std::mutex commitMutex_;
    std::mutex metaMutex_;
    Super committed_{};
    std::uint64_t idxEnd_ = 0;
#if defined(__linux__)
    bool warnedNoFallocate_ = false;
#endif

    // Maintenance thread.
    std::thread thread_;
    std::mutex maintMutex_;
    std::condition_variable maintCv_;
    bool stop_ = false;
    bool kick_ = false;
    std::atomic<bool> kickPending_{false};
    std::atomic<bool> stopping_{false};

public:
    MmapBackend(
        std::size_t keyBytes,
        Section const& keyValues,
        Scheduler& scheduler,
        beast::Journal journal)
        : j_(journal)
        , keyBytes_(keyBytes)
        , name_(get(keyValues, "path"))
        , scheduler_(scheduler)
        , syncInterval_(parseSyncInterval(keyValues))
        , initialSlots_(parseInitialSlots(keyValues))
        , configuredSegShift_(parseSegShift(keyValues))
        , segs_(new std::atomic<std::uint8_t*>[kMaxSegments]())
    {
        if (name_.empty())
            Throw<std::runtime_error>(
                "nodestore: Missing path in mmap backend");
        if (keyBytes_ != sizeof(RecHdr::key))
            Throw<std::runtime_error>(
                "nodestore: mmap backend requires 32 byte keys");
    }

    ~MmapBackend() override
    {
        try
        {
            // close can throw and we don't want the destructor to throw.
            close();
        }
        catch (std::exception const&)
        {
            // close() has already logged the error.
        }
    }

    std::string
    getName() override
    {
        return name_;
    }

    void
    open(bool createIfMissing) override
    {
        using namespace boost::filesystem;
        if (open_)
        {
            JLOG(j_.error()) << "mmap nodestore: database is already open";
            return;
        }

        auto const dir = path(name_);
        auto const datPath = (dir / "mmap.dat").string();
        auto const idxPath = (dir / "mmap.idx").string();

        // mmap.idx is renamed into place as the last step of creation, so
        // its presence is what says the store was fully created.
        if (!exists(idxPath))
        {
            if (!createIfMissing)
                Throw<std::runtime_error>(
                    "mmap nodestore: no database at " + name_);
            create(dir.string(), datPath, idxPath);
        }

        try
        {
            openFiles(datPath, idxPath);
        }
        catch (...)
        {
            releaseFiles();
            throw;
        }

        {
            std::lock_guard lock(maintMutex_);
            stop_ = false;
            kick_ = true;  // top up the preallocation straight away
        }
        stopping_ = false;
        open_ = true;
        thread_ = std::thread([this] { maintain(); });
    }

    bool
    isOpen() override
    {
        return open_;
    }

    void
    close() override
    {
        if (!open_)
            return;

        {
            std::lock_guard lock(maintMutex_);
            stop_ = true;
        }
        stopping_ = true;
        maintCv_.notify_all();
        if (thread_.joinable())
            thread_.join();

        std::exception_ptr failure;
        try
        {
            // No point syncing what is about to be deleted.
            if (!deletePath_)
                commit(true);
        }
        catch (std::exception const& e)
        {
            // Log to make sure the nature of the error gets to the user.
            JLOG(j_.fatal()) << "mmap nodestore close() failed: " << e.what();
            failure = std::current_exception();
        }

        {
            std::lock_guard lock(writeMutex_);
            open_ = false;
            table_.store(nullptr, std::memory_order_release);
            rebuild_.reset();
            retired_.clear();
            growError_.clear();
        }
        writeCv_.notify_all();
        kickPending_ = false;
        releaseFiles();

        if (deletePath_)
        {
            boost::system::error_code ec;
            boost::filesystem::remove_all(name_, ec);
            if (ec)
            {
                JLOG(j_.fatal()) << "Filesystem remove_all of " << name_
                                 << " failed with: " << ec.message();
            }
        }

        if (failure)
            std::rethrow_exception(failure);
    }

    Status
    fetch(void const* key, std::shared_ptr<NodeObject>* pno) override
    {
        pno->reset();
        auto const hash = hashKey(key);
        bool corrupt = false;

        for (;;)
        {
            Table const* const t = table_.load(std::memory_order_acquire);
            if (t == nullptr)
                return notFound;

            auto i = t->home(hash);
            for (std::uint64_t n = 0; n < t->nslots; ++n, i = t->next(i))
            {
                auto const ref = t->ref(i);
                if (ref == 0)
                    break;
                if (t->tag(i) != hash)
                    continue;

                std::uint8_t const* data;
                std::uint32_t size;
                switch (examine(ref, key, data, size))
                {
                    case Found::yes:
                        return decode(key, data, size, pno);
                    case Found::corrupt:
                        // Keep looking: a good copy stored after this one
                        // went bad sits further along the probe sequence.
                        corrupt = true;
                        break;
                    case Found::no:
                        break;
                }
            }

            // A miss in a table that was replaced while we were probing it
            // proves nothing, since a retired table is hole-punched. Entries
            // only ever move forward into the newer table.
            if (table_.load(std::memory_order_acquire) == t)
                break;
        }
        return corrupt ? dataCorrupt : notFound;
    }

    std::pair<std::vector<std::shared_ptr<NodeObject>>, Status>
    fetchBatch(std::vector<uint256 const*> const& hashes) override
    {
        std::vector<std::shared_ptr<NodeObject>> results;
        results.reserve(hashes.size());
        for (auto const& h : hashes)
        {
            std::shared_ptr<NodeObject> nObj;
            Status status = fetch(h->begin(), &nObj);
            if (status != ok)
                results.push_back({});
            else
                results.push_back(nObj);
        }

        return {results, ok};
    }

    void
    store(std::shared_ptr<NodeObject> const& no) override
    {
        BatchWriteReport report;
        report.writeCount = 1;
        auto const start = std::chrono::steady_clock::now();
        doInsert(no);
        report.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        scheduler_.onBatchWrite(report);
    }

    void
    storeBatch(Batch const& batch) override
    {
        BatchWriteReport report;
        report.writeCount = batch.size();
        auto const start = std::chrono::steady_clock::now();
        for (auto const& e : batch)
            doInsert(e);
        report.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        scheduler_.onBatchWrite(report);
    }

    void
    sync() override
    {
        // The maintenance thread commits every mmap_sync_interval_ms.
        // Callers that need a barrier use syncDurable().
    }

    bool
    syncDurable() override
    {
        if (!open_)
            return false;
        commit(false);
        return true;
    }

    void
    for_each(std::function<void(std::shared_ptr<NodeObject>)> f) override
    {
        // Walks the index, not the log: after an unclean shutdown the log
        // can hold torn records that only the index knows to skip.
        Table const* t;
        {
            std::lock_guard lock(writeMutex_);
            t = table_.load(std::memory_order_relaxed);
            if (t == nullptr)
                return;
            // The maintenance thread can replace this table at any time.
            // Keep it from being punched before the walk is over.
            ++walkers_;
        }
        scope_exit const walkDone([this]() noexcept {
            std::lock_guard lock(writeMutex_);
            --walkers_;
        });
        for (std::uint64_t i = 0; i < t->nslots; ++i)
        {
            auto const ref = t->ref(i);
            if (ref == 0)
                continue;
            RecHdr hdr;
            std::uint8_t const* data;
            if (!loadHeader(ref, hdr, data) || !payloadOk(ref, hdr, data))
                continue;
            std::shared_ptr<NodeObject> no;
            if (decode(hdr.key, data, hdr.size, &no) == ok)
                f(no);
        }
    }

    int
    getWriteLoad() override
    {
        return 0;
    }

    void
    setDeletePath() override
    {
        // Other threads can still be reading from a backend that has just
        // been rotated out, so only mark it; close() does the removal.
        deletePath_ = true;
    }

    int
    fdRequired() const override
    {
        return 3;
    }

private:
    //--------------------------------------------------------------------------
    // Configuration

    static std::chrono::milliseconds
    parseSyncInterval(Section const& keyValues)
    {
        auto const ms = get<std::int64_t>(
            keyValues, "mmap_sync_interval_ms", std::int64_t{1000});
        if (ms < 0 || ms > 3600 * 1000)
            Throw<std::runtime_error>(
                "Invalid mmap_sync_interval_ms: must be between 0 and "
                "3600000");
        return std::chrono::milliseconds{ms};
    }

    static std::uint64_t
    parseInitialSlots(Section const& keyValues)
    {
        auto const n =
            get<std::uint64_t>(keyValues, "mmap_initial_slots", kDefaultSlots);
        if (n < kMinSlots || n > (std::uint64_t{1} << 40))
            Throw<std::runtime_error>(
                "Invalid mmap_initial_slots: must be between 1024 and 2^40");
        return std::bit_ceil(n);
    }

    static unsigned
    parseSegShift(Section const& keyValues)
    {
        auto const mb = get<std::uint64_t>(
            keyValues, "mmap_segment_mb", std::uint64_t{1024});
        if (mb < 1 || mb > 65536 || !std::has_single_bit(mb))
            Throw<std::runtime_error>(
                "Invalid mmap_segment_mb: must be a power of 2 between 1 and "
                "65536");
        return 20 + static_cast<unsigned>(std::countr_zero(mb));
    }

    //--------------------------------------------------------------------------
    // Hashing

    std::uint64_t
    hashKey(void const* key) const
    {
        // Salted so that nobody can grind keys into one neighbourhood of
        // the table; the keys themselves are hashes an attacker can choose
        // prefixes of cheaply.
        return XXH3_64bits_withSeed(key, sizeof(RecHdr::key), salt_);
    }

    std::uint64_t
    checksum(void const* data, std::size_t size) const
    {
        return XXH3_64bits_withSeed(data, size, ~salt_);
    }

    //--------------------------------------------------------------------------
    // Files

    void
    setGeometry(unsigned segShift)
    {
        segShift_ = segShift;
        segSize_ = std::uint64_t{1} << segShift;
        segMask_ = segSize_ - 1;
        // A record has to fit in one segment with room to spare; the size
        // field is 32 bits.
        maxPayload_ = std::min<std::uint64_t>(
            segSize_ / 2, std::numeric_limits<std::uint32_t>::max());
    }

    // Reserve disk for [off, off + len) and make sure the file covers it.
    void
    preallocate(int fd, std::uint64_t off, std::uint64_t len)
    {
#if defined(__linux__)
        for (;;)
        {
            if (::fallocate(
                    fd, 0, static_cast<off_t>(off), static_cast<off_t>(len)) ==
                0)
                return;
            if (errno == EINTR)
                continue;
            if (errno != EOPNOTSUPP && errno != ENOSYS)
                throwErrno("fallocate");
            break;
        }
        if (!warnedNoFallocate_)
        {
            warnedNoFallocate_ = true;
            JLOG(j_.warn())
                << "mmap nodestore: the filesystem holding " << name_
                << " does not support fallocate; the files will be sparse "
                   "and running out of disk space will kill the process "
                   "with SIGBUS";
        }
#endif
        if (fileSize(fd) < off + len &&
            ::ftruncate(fd, static_cast<off_t>(off + len)) != 0)
            throwErrno("ftruncate");
    }

    static void
    punch(int fd, std::uint64_t off, std::uint64_t len)
    {
#if defined(__linux__)
        // Best effort: a filesystem that cannot punch holes just keeps the
        // old table's blocks until the files are deleted.
        ::fallocate(
            fd,
            FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
            static_cast<off_t>(off),
            static_cast<off_t>(len));
#else
        (void)fd;
        (void)off;
        (void)len;
#endif
    }

    void
    create(
        std::string const& dir,
        std::string const& datPath,
        std::string const& idxPath)
    {
        using namespace boost::filesystem;
        create_directories(dir);

        // A bare header with no index is what an interrupted create leaves
        // behind. Anything bigger held real data: don't touch it.
        if (exists(datPath))
        {
            if (file_size(datPath) > kDataStart)
                Throw<std::runtime_error>(
                    "mmap nodestore: " + datPath +
                    " exists but mmap.idx is missing; refusing to overwrite");
            boost::filesystem::remove(datPath);
        }

        DatHeader dh{};
        std::memcpy(dh.magic, kDatMagic, sizeof(dh.magic));
        dh.version = kVersion;
        dh.keyBytes = static_cast<std::uint32_t>(keyBytes_);
        dh.uid = random64();
        dh.salt = random64();
        dh.segShift = configuredSegShift_;

        Super sb{};
        std::memcpy(sb.magic, kIdxMagic, sizeof(sb.magic));
        sb.version = kVersion;
        sb.flags = kFlagClean;
        sb.seq = 1;
        sb.uid = dh.uid;
        sb.salt = dh.salt;
        sb.keyBytes = dh.keyBytes;
        sb.segShift = dh.segShift;
        sb.tableOff = kIdxAlign;
        sb.tableSlots = initialSlots_;
        sb.tail = kDataStart;
        sb.allocEnd = kDataStart;
        sb.count = 0;
        sb.check = XXH3_64bits(&sb, offsetof(Super, check));

        std::vector<std::uint8_t> page(kPage, 0);

        int fd = ::open(
            datPath.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0)
            throwErrno("create " + datPath);
        try
        {
            std::memcpy(page.data(), &dh, sizeof(dh));
            pwriteAll(fd, page.data(), page.size(), 0);
            syncFd(fd);
        }
        catch (...)
        {
            ::close(fd);
            throw;
        }
        ::close(fd);

        auto const tmpPath = idxPath + ".tmp";
        fd = ::open(
            tmpPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0)
            throwErrno("create " + tmpPath);
        try
        {
            std::fill(page.begin(), page.end(), 0);
            std::memcpy(page.data(), &sb, sizeof(sb));
            // seq 1 is odd and lives in the second superblock page.
            pwriteAll(fd, page.data(), page.size(), kPage);
            preallocate(fd, sb.tableOff, sb.tableSlots * kSlotBytes);
            syncFd(fd);
        }
        catch (...)
        {
            ::close(fd);
            throw;
        }
        ::close(fd);

        boost::filesystem::rename(tmpPath, idxPath);
        syncDirectory(dir);
    }

    void
    openFiles(std::string const& datPath, std::string const& idxPath)
    {
        datFd_ = ::open(datPath.c_str(), O_RDWR | O_CLOEXEC);
        if (datFd_ < 0)
            throwErrno("open " + datPath);
        idxFd_ = ::open(idxPath.c_str(), O_RDWR | O_CLOEXEC);
        if (idxFd_ < 0)
            throwErrno("open " + idxPath);
        superFd_ = ::open(idxPath.c_str(), O_RDWR | O_DSYNC | O_CLOEXEC);
        if (superFd_ < 0)
            throwErrno("open " + idxPath);

        // The newer of the two superblocks that passes its checksum.
        std::optional<Super> best;
        for (std::uint64_t n = 0; n < 2; ++n)
        {
            Super sb;
            if (!preadAll(idxFd_, &sb, sizeof(sb), n * kPage))
                continue;
            if (std::memcmp(sb.magic, kIdxMagic, sizeof(sb.magic)) != 0 ||
                sb.check != XXH3_64bits(&sb, offsetof(Super, check)))
                continue;
            if (!best || sb.seq > best->seq)
                best = sb;
        }
        if (!best)
            Throw<std::runtime_error>(
                "mmap nodestore: no valid superblock in " + idxPath);
        Super const& sb = *best;

        DatHeader dh;
        if (!preadAll(datFd_, &dh, sizeof(dh), 0) ||
            std::memcmp(dh.magic, kDatMagic, sizeof(dh.magic)) != 0)
            Throw<std::runtime_error>(
                "mmap nodestore: " + datPath + " is not a mmap data file");
        if (sb.version != kVersion || dh.version != kVersion)
            Throw<std::runtime_error>(
                "mmap nodestore: unsupported format version in " + name_);
        if (dh.uid != sb.uid || dh.salt != sb.salt ||
            dh.segShift != sb.segShift)
            Throw<std::runtime_error>(
                "mmap nodestore: mmap.dat and mmap.idx in " + name_ +
                " do not belong together");
        if (sb.keyBytes != keyBytes_)
            Throw<std::runtime_error>("mmap nodestore: key size mismatch");

        auto const tableBytes = sb.tableSlots * kSlotBytes;
        if (sb.segShift < 20 || sb.segShift > 36 || sb.tableSlots < kMinSlots ||
            !std::has_single_bit(sb.tableSlots) || sb.tableOff < kIdxAlign ||
            sb.tableOff % kIdxAlign != 0 || sb.tail < kDataStart ||
            sb.allocEnd < kDataStart ||
            fileSize(idxFd_) < sb.tableOff + tableBytes ||
            fileSize(datFd_) < sb.tail)
            Throw<std::runtime_error>(
                "mmap nodestore: database in " + name_ + " is damaged");

        salt_ = sb.salt;
        setGeometry(sb.segShift);

        bool const clean = (sb.flags & kFlagClean) != 0;
        auto const allocEnd = std::max(sb.allocEnd, sb.tail);
        if (allocEnd > kMaxSegments * segSize_)
            Throw<std::runtime_error>(
                "mmap nodestore: database in " + name_ + " is damaged");
        // The superblock can reach the disk before the file's new size does.
        // Reserve the space again rather than leave a hole that could raise
        // SIGBUS on a full disk.
        if (auto const size = fileSize(datFd_); size < allocEnd)
            preallocate(datFd_, size, allocEnd - size);
        mapSegments(allocEnd);

        // Drop whatever is not the live table: older generations that were
        // not punched yet, or a rebuild that never finished.
        idxEnd_ = sb.tableOff + tableBytes;
        if (fileSize(idxFd_) > idxEnd_ &&
            ::ftruncate(idxFd_, static_cast<off_t>(idxEnd_)) != 0)
            throwErrno("ftruncate");
        if (sb.tableOff > kIdxAlign)
            punch(idxFd_, kIdxAlign, sb.tableOff - kIdxAlign);

        auto table = mapTable(sb.tableOff, sb.tableSlots);
        auto tail = sb.tail;
        count_ = sb.count;
        if (!clean)
        {
            // Slots written after the last commit are in the table but not
            // in the committed count, and the records they name may never
            // have reached the disk. Check each of those now: keep the ones
            // that are whole, and retire the rest so that no slot is left
            // pointing at space that is about to be written again.
            ::madvise(table->words, table->bytes, MADV_SEQUENTIAL);
            std::uint64_t filled = 0;
            std::uint64_t dropped = 0;
            for (std::uint64_t i = 0; i < table->nslots; ++i)
            {
                auto const ref = table->words[2 * i + 1];
                if (ref == 0)
                    continue;
                ++filled;
                if (ref < sb.tail)
                    continue;  // committed
                if (auto const end =
                        intactEnd(ref, table->words[2 * i], allocEnd))
                {
                    tail = std::max(tail, end);
                }
                else if (ref != kDeadRef)
                {
                    table->words[2 * i + 1] = kDeadRef;
                    ++dropped;
                }
            }
            ::madvise(table->words, table->bytes, MADV_RANDOM);
            count_ = filled;
            tail = alignUp(tail, 8);

            JLOG(j_.warn())
                << "mmap nodestore: " << name_
                << " was not closed cleanly; kept " << (tail - sb.tail)
                << " bytes written after the last commit, dropped " << dropped
                << " incomplete objects";
        }
        tail_.store(tail, std::memory_order_release);
        allocEnd_.store(allocEnd, std::memory_order_release);
        table_.store(table.get(), std::memory_order_release);
        tables_.push_back(std::move(table));

        if (!clean)
        {
            // The records kept and the slots retired above may exist only in
            // the page cache. The superblock written below vouches for them,
            // so they have to be durable first, as in commit().
            syncFd(datFd_);
            auto const& live = *tables_.back();
            if (::msync(live.words, live.bytes, MS_SYNC) != 0)
                throwErrno("msync index");
        }

        // From here on the files are "in use": record that before anything
        // is written, so that a crash is recognized as one.
        committed_ = sb;
        auto next = sb;
        next.flags = 0;
        next.tail = tail;
        next.allocEnd = allocEnd;
        next.count = count_;
        writeSuper(next);
    }

    // For a slot found after an unclean shutdown: the offset just past its
    // record if the record is whole and is the one the slot's tag names,
    // otherwise 0. Nothing is ever written at or past `allocEnd`.
    std::uint64_t
    intactEnd(std::uint64_t ref, std::uint64_t tag, std::uint64_t allocEnd)
        const
    {
        if (ref < kDataStart || (ref & 7) != 0 ||
            ref + sizeof(RecHdr) > allocEnd)
            return 0;
        // Checked before segs_ is indexed: for a ref close to 2^64 the sum
        // above wraps around, and this is what rejects it.
        auto const segOff = ref & segMask_;
        if (segOff + sizeof(RecHdr) > segSize_)
            return 0;
        std::uint8_t const* const base =
            segs_[ref >> segShift_].load(std::memory_order_acquire);
        if (base == nullptr)
            return 0;
        RecHdr hdr;
        std::memcpy(&hdr, base + segOff, sizeof(hdr));
        auto const end = ref + sizeof(RecHdr) + hdr.size;
        if (hdr.size > maxPayload_ ||
            segOff + sizeof(RecHdr) + hdr.size > segSize_ || end > allocEnd ||
            hashKey(hdr.key) != tag ||
            checksum(base + segOff + sizeof(RecHdr), hdr.size) != hdr.check)
            return 0;
        return end;
    }

    void
    releaseFiles()
    {
        table_.store(nullptr, std::memory_order_release);
        for (auto const& t : tables_)
            ::munmap(t->words, t->bytes);
        tables_.clear();
        for (std::size_t n = 0; n < mappedSegs_; ++n)
        {
            if (auto const p = segs_[n].exchange(nullptr))
                ::munmap(p, segSize_);
        }
        mappedSegs_ = 0;
        for (int* fd : {&datFd_, &idxFd_, &superFd_})
        {
            if (*fd >= 0)
                ::close(*fd);
            *fd = -1;
        }
        tail_ = 0;
        allocEnd_ = 0;
        count_ = 0;
    }

    std::unique_ptr<Table>
    mapTable(std::uint64_t off, std::uint64_t nslots)
    {
        auto t = std::make_unique<Table>();
        t->nslots = nslots;
        t->shift = 64 - static_cast<unsigned>(std::countr_zero(nslots));
        t->fileOff = off;
        t->bytes = nslots * kSlotBytes;
        void* const p = ::mmap(
            nullptr,
            t->bytes,
            PROT_READ | PROT_WRITE,
            MAP_SHARED,
            idxFd_,
            static_cast<off_t>(off));
        if (p == MAP_FAILED)
            throwErrno("mmap index");
        // Lookups land on a uniformly random page. Read-ahead would only
        // pull in pages nobody asked for and evict ones somebody did.
        ::madvise(p, t->bytes, MADV_RANDOM);
        t->words = static_cast<std::uint64_t*>(p);
        return t;
    }

    // Map every segment that holds a byte below `end`. Caller holds
    // metaMutex_, or is open().
    void
    mapSegments(std::uint64_t end)
    {
        auto const want =
            static_cast<std::size_t>(alignUp(end, segSize_) >> segShift_);
        for (; mappedSegs_ < want; ++mappedSegs_)
        {
            void* const p = ::mmap(
                nullptr,
                segSize_,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                datFd_,
                static_cast<off_t>(mappedSegs_ << segShift_));
            if (p == MAP_FAILED)
                throwErrno("mmap data");
            ::madvise(p, segSize_, MADV_RANDOM);
            segs_[mappedSegs_].store(
                static_cast<std::uint8_t*>(p), std::memory_order_release);
        }
    }

    // Write `next` as the new superblock; it becomes committed_ only once
    // it is durable. Caller holds metaMutex_, or is open().
    void
    writeSuper(Super next)
    {
        next.seq = committed_.seq + 1;
        next.check = XXH3_64bits(&next, offsetof(Super, check));
        alignas(8) std::uint8_t page[kPage] = {};
        std::memcpy(page, &next, sizeof(next));
        pwriteAll(superFd_, page, sizeof(page), (next.seq & 1) * kPage);
        committed_ = next;
    }

    static std::uint64_t
    chunkFor(std::uint64_t tail)
    {
        return std::clamp(alignUp(tail / 8, kMiB), kMinChunk, kMaxChunk);
    }

    // Grow the preallocated region so that it reaches at least `need` and
    // leaves a chunk of headroom past the write position. Caller holds
    // metaMutex_ and not writeMutex_.
    void
    extendData(std::uint64_t need)
    {
        auto const cur = allocEnd_.load(std::memory_order_relaxed);
        auto const tail = tail_.load(std::memory_order_acquire);
        auto const target =
            alignUp(std::max(need, tail + chunkFor(tail)), kMiB);
        if (target <= cur)
            return;
        if (target > kMaxSegments * segSize_)
            Throw<std::runtime_error>(
                "mmap nodestore: " + name_ +
                " has reached its maximum size; a store this large has to "
                "be created with a larger mmap_segment_mb");

        preallocate(datFd_, cur, target - cur);
        mapSegments(target);
        // Durable before the first byte is written there, so that recovery
        // knows how far slots on disk can point.
        auto next = committed_;
        next.allocEnd = target;
        writeSuper(next);
        allocEnd_.store(target, std::memory_order_release);
    }

    //--------------------------------------------------------------------------
    // Records

    // Read the record header a slot refers to, if it lies wholly inside
    // written, mapped space. Nothing about `ref` is taken on trust.
    bool
    loadHeader(std::uint64_t ref, RecHdr& hdr, std::uint8_t const*& data) const
    {
        auto const tail = tail_.load(std::memory_order_acquire);
        if (ref < kDataStart || (ref & 7) != 0 || ref + sizeof(RecHdr) > tail)
            return false;
        auto const segOff = ref & segMask_;
        if (segOff + sizeof(RecHdr) > segSize_)
            return false;
        std::uint8_t const* const base =
            segs_[ref >> segShift_].load(std::memory_order_acquire);
        if (base == nullptr)
            return false;
        std::memcpy(&hdr, base + segOff, sizeof(hdr));
        data = base + segOff + sizeof(RecHdr);
        return true;
    }

    // True if the payload the header describes is in bounds and matches
    // its checksum.
    bool
    payloadOk(std::uint64_t ref, RecHdr const& hdr, std::uint8_t const* data)
        const
    {
        auto const end = ref + sizeof(RecHdr) + hdr.size;
        return hdr.size <= maxPayload_ &&
            (ref & segMask_) + sizeof(RecHdr) + hdr.size <= segSize_ &&
            end <= tail_.load(std::memory_order_acquire) &&
            checksum(data, hdr.size) == hdr.check;
    }

    enum class Found { no, yes, corrupt };

    Found
    examine(
        std::uint64_t ref,
        void const* key,
        std::uint8_t const*& data,
        std::uint32_t& size) const
    {
        RecHdr hdr;
        if (!loadHeader(ref, hdr, data) ||
            std::memcmp(hdr.key, key, sizeof(hdr.key)) != 0)
            return Found::no;  // a stale slot, or the tag collided
        if (!payloadOk(ref, hdr, data))
            return Found::corrupt;
        size = hdr.size;
        return Found::yes;
    }

    static Status
    decode(
        void const* key,
        std::uint8_t const* data,
        std::uint32_t size,
        std::shared_ptr<NodeObject>* pno)
    {
        try
        {
            nudb::detail::buffer bf;
            auto const result = nodeobject_decompress(data, size, bf);
            DecodedBlob decoded(key, result.first, result.second);
            if (!decoded.wasOk())
                return dataCorrupt;
            *pno = decoded.createObject();
            return ok;
        }
        catch (std::exception const&)
        {
            return dataCorrupt;
        }
    }

    //--------------------------------------------------------------------------
    // Writing

    void
    doInsert(std::shared_ptr<NodeObject> const& no)
    {
        EncodedBlob e(no);
        nudb::detail::buffer bf;
        auto const result = nodeobject_compress(e.getData(), e.getSize(), bf);
        insert(e.getKey(), result.first, result.second);
    }

    void
    insert(void const* key, void const* data, std::size_t size)
    {
        if (size > maxPayload_)
            Throw<std::runtime_error>(
                "mmap nodestore: object too large to store");

        auto const hash = hashKey(key);
        auto const rec = alignUp(sizeof(RecHdr) + size, 8);
        RecHdr hdr{};
        std::memcpy(hdr.key, key, sizeof(hdr.key));
        hdr.size = static_cast<std::uint32_t>(size);
        hdr.check = checksum(data, size);

        // Touch the home slot first so that a cold index page is faulted in
        // before the lock is taken, not while holding it.
        if (auto const t = table_.load(std::memory_order_acquire))
            (void)t->ref(t->home(hash));

        for (;;)
        {
            std::uint64_t need = 0;
            {
                std::unique_lock lock(writeMutex_);
                if (!open_)
                    Throw<std::runtime_error>(
                        "mmap nodestore: store on a closed database");

                // Writers keep going while the index is being rebuilt, but
                // not past 7/8 full: beyond that probe sequences get long.
                Table* t = table_.load(std::memory_order_relaxed);
                while (count_ >= t->nslots - t->nslots / 8)
                {
                    if (!growError_.empty())
                        Throw<std::runtime_error>(
                            "mmap nodestore: cannot grow the index: " +
                            growError_);
                    kick();
                    writeCv_.wait_for(lock, std::chrono::milliseconds{50});
                    if (!open_)
                        Throw<std::runtime_error>(
                            "mmap nodestore: store on a closed database");
                    t = table_.load(std::memory_order_relaxed);
                }

                auto i = t->home(hash);
                for (std::uint64_t n = 0;; ++n, i = t->next(i))
                {
                    auto const ref = t->ref(i);
                    if (ref == 0)
                        break;
                    std::uint8_t const* have;
                    std::uint32_t haveSize;
                    if (t->tag(i) == hash &&
                        examine(ref, key, have, haveSize) == Found::yes)
                        return;  // already stored
                    if (n == t->nslots)
                        Throw<std::runtime_error>(
                            "mmap nodestore: index of " + name_ + " is full");
                }

                auto off = tail_.load(std::memory_order_relaxed);
                if ((off & segMask_) + rec > segSize_)
                    off = alignUp(off, segSize_);

                auto const allocEnd = allocEnd_.load(std::memory_order_acquire);
                if (off + rec <= allocEnd)
                {
                    std::uint8_t* const p = segs_[off >> segShift_].load(
                                                std::memory_order_acquire) +
                        (off & segMask_);
                    std::memcpy(p, &hdr, sizeof(hdr));
                    std::memcpy(p + sizeof(hdr), data, size);

                    // Order matters to lock-free readers: the record, then
                    // the tail that bounds it, then the slot naming it.
                    tail_.store(off + rec, std::memory_order_release);
                    t->publish(i, hash, off);
                    if (rebuild_ && i < rebuild_->cursor)
                        rebuild_->to->place(hash, off);
                    ++count_;

                    bool const wantGrow = !rebuild_ && growError_.empty() &&
                        count_ > t->nslots / 2;
                    bool const wantSpace =
                        allocEnd - (off + rec) < chunkFor(off) / 2;
                    lock.unlock();
                    if (wantGrow || wantSpace)
                        kick();
                    return;
                }
                need = off + rec;
            }

            // The maintenance thread normally keeps ahead of us. If it has
            // not, extend here and go round again: the index may have
            // changed while the lock was dropped.
            std::lock_guard meta(metaMutex_);
            if (allocEnd_.load(std::memory_order_relaxed) < need)
                extendData(need);
        }
    }

    //--------------------------------------------------------------------------
    // Durability

    // Make everything stored so far durable. With `clean`, also record that
    // the files were closed properly.
    void
    commit(bool clean)
    {
        std::lock_guard commitLock(commitMutex_);

        Table* table;
        std::uint64_t tail;
        std::uint64_t count;
        std::vector<Table*> retired;
        {
            std::lock_guard meta(metaMutex_);
            std::lock_guard lock(writeMutex_);
            table = table_.load(std::memory_order_relaxed);
            if (table == nullptr)
                return;
            tail = tail_.load(std::memory_order_relaxed);
            count = count_;
            // A for_each() that starts later walks the live table, so it is
            // enough to look for one here.
            if (walkers_ == 0)
                retired = retired_;
            if (!clean && retired.empty() && committed_.tail == tail &&
                committed_.count == count &&
                committed_.tableOff == table->fileOff)
                return;
        }

        // Data, then the index that points into it, then the superblock
        // that vouches for both. Stores and file growth carry on meanwhile.
        syncFd(datFd_);
        if (::msync(table->words, table->bytes, MS_SYNC) != 0)
            throwErrno("msync index");

        {
            std::lock_guard meta(metaMutex_);
            auto next = committed_;
            next.tableOff = table->fileOff;
            next.tableSlots = table->nslots;
            next.tail = tail;
            next.count = count;
            next.flags = clean ? kFlagClean : 0;
            writeSuper(next);
        }

        // No durable superblock names the older tables any more. Readers
        // still probing one see empty slots and retry on the live table.
        for (auto const t : retired)
        {
            punch(idxFd_, t->fileOff, t->bytes);
            t->punched = true;
        }
        if (!retired.empty())
        {
            std::lock_guard lock(writeMutex_);
            std::erase_if(retired_, [](Table* t) { return t->punched; });
        }
    }

    //--------------------------------------------------------------------------
    // Maintenance thread

    void
    kick()
    {
        if (kickPending_.exchange(true))
            return;
        {
            std::lock_guard lock(maintMutex_);
            kick_ = true;
        }
        maintCv_.notify_one();
    }

    void
    topUp()
    {
        auto const tail = tail_.load(std::memory_order_acquire);
        if (allocEnd_.load(std::memory_order_acquire) >=
            tail + chunkFor(tail) / 2)
            return;
        std::lock_guard meta(metaMutex_);
        extendData(0);
    }

    bool
    wantRebuild()
    {
        std::lock_guard lock(writeMutex_);
        auto const t = table_.load(std::memory_order_relaxed);
        return t != nullptr && !rebuild_ && count_ > t->nslots / 2;
    }

    // Build a table twice the size and switch to it. Stores carry on
    // throughout: the copy takes writeMutex_ a few thousand slots at a time,
    // and a store that lands behind the copy position is mirrored into the
    // new table.
    void
    grow(std::function<void()> const& between)
    {
        Table* from;
        {
            std::lock_guard lock(writeMutex_);
            from = table_.load(std::memory_order_relaxed);
        }

        Table* to;
        {
            std::lock_guard meta(metaMutex_);
            auto const off = alignUp(idxEnd_, kIdxAlign);
            auto const nslots = from->nslots * 2;
            preallocate(idxFd_, off, nslots * kSlotBytes);
            auto table = mapTable(off, nslots);
            idxEnd_ = off + table->bytes;
            to = table.get();
            std::lock_guard lock(writeMutex_);
            tables_.push_back(std::move(table));
            rebuild_.emplace(Rebuild{to, 0});
        }

        constexpr std::uint64_t step = 8192;
        constexpr std::uint64_t window = 4 * kMiB / kSlotBytes;
        for (std::uint64_t done = 0;;)
        {
            if (stopping_)
            {
                // Abandon it; open() discards the half-built table.
                std::lock_guard lock(writeMutex_);
                rebuild_.reset();
                return;
            }

            if (done % window == 0)
            {
                // Read ahead for the sweep without turning read-ahead on
                // for everybody else using this mapping.
                auto const n = std::min(window, from->nslots - done);
                ::madvise(
                    from->words + 2 * done, n * kSlotBytes, MADV_WILLNEED);
            }

            {
                std::lock_guard lock(writeMutex_);
                auto& c = rebuild_->cursor;
                auto const end = std::min(c + step, from->nslots);
                for (; c < end; ++c)
                {
                    auto const ref = from->words[2 * c + 1];
                    if (ref != 0 && ref != kDeadRef)
                        to->place(from->words[2 * c], ref);
                }
                done = c;
                if (c == from->nslots)
                {
                    table_.store(to, std::memory_order_release);
                    retired_.push_back(from);
                    rebuild_.reset();
                    break;
                }
            }

            if (done % window == 0)
                between();
        }
        writeCv_.notify_all();
    }

    void
    maintain()
    {
        beast::setCurrentThreadName("mmap nodestore");
        using clock = std::chrono::steady_clock;
        auto const poll = std::chrono::milliseconds{250};
        auto nextCommit = clock::now() + syncInterval_;
        auto retryGrowAt = clock::time_point{};
        auto quietUntil = clock::time_point{};

        auto const commitIfDue = [&] {
            if (syncInterval_.count() == 0 || clock::now() < nextCommit)
                return;
            auto const start = clock::now();
            commit(false);
            // Never spend more than about a fifth of the time syncing,
            // however slow the disk or large the backlog.
            auto const took = clock::now() - start;
            nextCommit = clock::now() +
                std::max<clock::duration>(syncInterval_, 4 * took);
        };

        for (;;)
        {
            {
                std::unique_lock lock(maintMutex_);
                auto wake = clock::now() + poll;
                if (syncInterval_.count() != 0)
                    wake = std::min(wake, nextCommit);
                maintCv_.wait_until(
                    lock, wake, [this] { return stop_ || kick_; });
                if (stop_)
                    return;
                kick_ = false;
            }
            kickPending_ = false;

            // After a failure (a full disk, say) every store kicks us; don't
            // retry, and don't log, more than about once a second.
            if (clock::now() < quietUntil)
                continue;

            try
            {
                // Without space for new data, what is already stored still
                // has to be committed, and writers waiting for the index to
                // grow still have to get an answer. Report the failure last.
                std::exception_ptr topUpFailure;
                try
                {
                    topUp();
                }
                catch (std::exception const&)
                {
                    topUpFailure = std::current_exception();
                }

                while (!stopping_ && clock::now() >= retryGrowAt &&
                       wantRebuild())
                {
                    try
                    {
                        grow([&] {
                            // The copy must run to completion whatever
                            // happens here; the code below reports it.
                            try
                            {
                                topUp();
                                commitIfDue();
                            }
                            catch (std::exception const&)
                            {
                            }
                        });
                    }
                    catch (std::exception const& e)
                    {
                        JLOG(j_.error())
                            << "mmap nodestore: growing the index of " << name_
                            << " failed: " << e.what();
                        retryGrowAt = clock::now() + std::chrono::seconds{5};
                        std::lock_guard lock(writeMutex_);
                        growError_ = e.what();
                        break;
                    }
                    {
                        std::lock_guard lock(writeMutex_);
                        growError_.clear();
                    }
                    // Until a superblock names the new table, a crash falls
                    // back to the old one, which no longer sees new entries.
                    // Close that window now, whatever the commit schedule.
                    if (!stopping_)
                        commit(false);
                }
                commitIfDue();
                if (topUpFailure)
                    std::rethrow_exception(topUpFailure);
            }
            catch (std::exception const& e)
            {
                JLOG(j_.error()) << "mmap nodestore: maintenance of " << name_
                                 << " failed: " << e.what();
                quietUntil = clock::now() + std::chrono::seconds{1};
                nextCommit = std::max(nextCommit, quietUntil);
            }
        }
    }
};

//------------------------------------------------------------------------------

class MmapFactory : public Factory
{
public:
    MmapFactory()
    {
        Manager::instance().insert(*this);
    }

    ~MmapFactory() override
    {
        Manager::instance().erase(*this);
    }

    std::string
    getName() const override
    {
        return "mmap";
    }

    std::unique_ptr<Backend>
    createInstance(
        size_t keyBytes,
        Section const& keyValues,
        std::size_t,
        Scheduler& scheduler,
        beast::Journal journal) override
    {
        return std::make_unique<MmapBackend>(
            keyBytes, keyValues, scheduler, journal);
    }
};

static MmapFactory mmapFactory;

}  // namespace NodeStore
}  // namespace ripple

#endif  // defined(__linux__) || defined(__APPLE__)
