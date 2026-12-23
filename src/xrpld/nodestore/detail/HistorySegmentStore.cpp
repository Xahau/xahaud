//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 XRPL Labs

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

#include <xrpld/nodestore/detail/HistorySegmentStore.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>

namespace ripple {
namespace NodeStore {

namespace {

constexpr std::uint32_t recordMagic = 0x54534846;  // "FHST"
constexpr std::size_t checkAt = 16;
char const* const layoutName = "segments.layout";
char const* const layoutTmpName = "segments.layout.tmp";

// Record header layout (recordHeaderSize bytes), then len bytes of data:
//   0 magic  4 type  8 seq  12 len  16 check  24 hash[32]

inline void
put32(std::uint8_t* p, std::uint32_t v)
{
    std::memcpy(p, &v, 4);
}

inline void
put64(std::uint8_t* p, std::uint64_t v)
{
    std::memcpy(p, &v, 8);
}

inline std::uint32_t
get32(std::uint8_t const* p)
{
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline std::uint64_t
get64(std::uint8_t const* p)
{
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

std::uint64_t
checksum(std::uint8_t const* hdr, std::uint8_t const* data, std::size_t len)
{
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    XXH3_64bits_update(&state, hdr, checkAt);
    XXH3_64bits_update(
        &state,
        hdr + checkAt + 8,
        HistorySegmentStore::recordHeaderSize - checkAt - 8);
    XXH3_64bits_update(&state, data, len);
    return XXH3_64bits_digest(&state);
}

bool
parseName(std::string const& name, std::uint32_t& first)
{
    // seg-0000012800.hist
    if (name.size() != 19 || name.compare(0, 4, "seg-") != 0 ||
        name.compare(14, 5, ".hist") != 0)
        return false;
    std::uint64_t v = 0;
    for (std::size_t i = 4; i < 14; ++i)
    {
        if (name[i] < '0' || name[i] > '9')
            return false;
        v = v * 10 + static_cast<unsigned>(name[i] - '0');
    }
    if (v > std::numeric_limits<std::uint32_t>::max())
        return false;
    first = static_cast<std::uint32_t>(v);
    return true;
}

}  // namespace

HistorySegmentStore::HistorySegmentStore(
    Options options,
    beast::Journal journal)
    : options_(std::move(options)), j_(journal)
{
    if (options_.path.empty())
        Throw<std::runtime_error>("history segment store needs a path");
    if (options_.segmentLedgers == 0)
        Throw<std::runtime_error>("segment_ledgers must be at least 1");
    if (options_.maxOpenFiles == 0)
        Throw<std::runtime_error>("history needs at least 1 open file");
}

HistorySegmentStore::~HistorySegmentStore()
{
    try
    {
        close();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "history close: " << e.what();
    }
}

std::string
HistorySegmentStore::segmentPath(std::uint32_t first) const
{
    char name[32];
    std::snprintf(name, sizeof(name), "seg-%010" PRIu32 ".hist", first);
    return (boost::filesystem::path(options_.path) / name).string();
}

void
HistorySegmentStore::open()
{
    namespace fs = boost::filesystem;
    std::lock_guard lock(mutex_);
    if (open_)
        return;

    flat::createDirectories(options_.path, options_.syncMode, io_);
    segments_.clear();
    index_.clear();
    pendingBytes_ = 0;
    maxSeq_ = 0;
    openFiles_ = 0;
    dirNeedsSync_ = false;

    std::vector<std::uint32_t> firsts;
    for (fs::directory_iterator it(options_.path), end; it != end; ++it)
    {
        std::uint32_t first;
        if (fs::is_regular_file(it->path()) &&
            parseName(it->path().filename().string(), first))
            firsts.push_back(first);
    }
    checkLayout(firsts);
    std::sort(firsts.begin(), firsts.end());
    for (auto const first : firsts)
        scan(first, segments_[first]);
    // A crash can leave segment names (and records, see scan()) that were
    // never synced but are visible through the page cache. Callers treat
    // indexed records as already stored, so they must cross a durability
    // barrier before a state commit relies on them: the next flush syncs
    // the directory as well as every scanned segment.
    dirNeedsSync_ = !firsts.empty();

    open_ = true;
    JLOG(j_.info()) << "history: opened " << options_.path << " with "
                    << segments_.size() << " segments, " << index_.size()
                    << " objects";
}

void
HistorySegmentStore::checkLayout(std::vector<std::uint32_t> const& firsts)
{
    namespace fs = boost::filesystem;
    auto const width = options_.segmentLedgers;
    auto const path = (fs::path(options_.path) / layoutName).string();
    std::string const prefix = "segment_ledgers=";

    if (fs::exists(path))
    {
        flat::File f;
        f.open(path);
        std::string text(f.size(), '\0');
        text.resize(f.read(text.data(), text.size(), 0));
        std::uint64_t stored = 0;
        bool ok = text.compare(0, prefix.size(), prefix) == 0 &&
            text.size() > prefix.size();
        for (std::size_t i = prefix.size(); ok && i < text.size(); ++i)
        {
            if (text[i] == '\n')
                break;
            ok = text[i] >= '0' && text[i] <= '9' && stored < (1ull << 32);
            stored = stored * 10 + static_cast<unsigned>(text[i] - '0');
        }
        if (!ok || stored == 0 || stored > 0xffffffffull)
            Throw<std::runtime_error>("history: unreadable " + path);
        // Expiry derives each segment's last ledger from the width: a
        // different one could unlink a segment still holding live history.
        if (stored != width)
            Throw<std::runtime_error>(
                "history in " + options_.path +
                " was written with segment_ledgers=" + std::to_string(stored) +
                ", not " + std::to_string(width) +
                ": set segment_ledgers back or remove the history directory");
        return;
    }

    // No record: a new store, or one written before the width was kept.
    // Segment names must at least fall on multiples of the width.
    for (auto const first : firsts)
    {
        if (first % width != 0)
            Throw<std::runtime_error>(
                "history segment " + segmentPath(first) +
                " does not start on a multiple of segment_ledgers=" +
                std::to_string(width) +
                ": it was written with another segment_ledgers");
    }
    if (!firsts.empty())
    {
        JLOG(j_.warn()) << "history: recording segment_ledgers=" << width
                        << " for existing history in " << options_.path;
    }

    auto const text = prefix + std::to_string(width) + "\n";
    auto const tmp = (fs::path(options_.path) / layoutTmpName).string();
    {
        flat::File f;
        f.open(tmp);
        f.truncate(0);
        f.write(text.data(), text.size(), 0, io_);
        f.sync(options_.syncMode, io_);
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0)
        flat::throwErrno("rename", tmp);
    flat::syncDirectory(options_.path, options_.syncMode, io_);
}

flat::File&
HistorySegmentStore::handle(std::uint32_t first, Segment& seg) const
{
    seg.lastUse = ++useClock_;
    if (seg.file.isOpen())
        return seg.file;
    evict(first);
    seg.file.open(segmentPath(first));
    ++openFiles_;
    return seg.file;
}

void
HistorySegmentStore::evict(std::uint32_t keep) const
{
    while (openFiles_ >= options_.maxOpenFiles)
    {
        Segment* victim = nullptr;
        for (auto& [first, seg] : segments_)
        {
            if (first != keep && seg.file.isOpen() &&
                (!victim || seg.lastUse < victim->lastUse))
                victim = &seg;
        }
        if (!victim)
            return;
        if (victim->needsSync)
        {
            victim->file.sync(options_.syncMode, io_);
            victim->needsSync = false;
        }
        closeHandle(*victim);
    }
}

void
HistorySegmentStore::closeHandle(Segment& seg) const
{
    if (!seg.file.isOpen())
        return;
    seg.file.close();
    --openFiles_;
}

void
HistorySegmentStore::scan(std::uint32_t first, Segment& seg)
{
    auto& file = handle(first, seg);
    auto const size = file.size();
    std::vector<std::uint8_t> data;
    std::uint64_t offset = 0;
    while (offset + recordHeaderSize <= size)
    {
        std::uint8_t hdr[recordHeaderSize];
        if (file.read(hdr, recordHeaderSize, offset) != recordHeaderSize ||
            get32(hdr) != recordMagic)
            break;
        auto const len = get32(hdr + 12);
        if (len > size - offset - recordHeaderSize)
            break;
        data.resize(len);
        if (file.read(data.data(), len, offset + recordHeaderSize) != len ||
            checksum(hdr, data.data(), len) != get64(hdr + checkAt))
            break;

        uint256 hash;
        std::memcpy(hash.data(), hdr + 24, 32);
        auto const seq = get32(hdr + 8);
        // The newest segment holding a copy wins, as on append, whatever
        // order the files are scanned in.
        Loc const loc{offset, first, len};
        if (auto [it, inserted] = index_.try_emplace(hash, loc);
            !inserted && it->second.segment <= first)
            it->second = loc;
        seg.keys.push_back(hash);
        maxSeq_ = std::max(maxSeq_, seq);
        offset += recordHeaderSize + len;
    }

    if (offset != size)
    {
        JLOG(j_.warn()) << "history: cutting " << (size - offset)
                        << " bytes of incomplete records from "
                        << segmentPath(first);
        file.truncate(offset);
    }
    seg.written = offset;
    // Records that a crash left unsynced are indexed like synced ones, and
    // append() and contains() then treat them as stored: sync them at the
    // next flush (or eviction) so no state commit depends on bytes that
    // only live in the page cache.
    seg.needsSync = offset != 0;
}

void
HistorySegmentStore::close()
{
    std::lock_guard lock(mutex_);
    if (!open_)
        return;
    std::exception_ptr error;
    try
    {
        flushLocked();
    }
    catch (...)
    {
        error = std::current_exception();
    }
    segments_.clear();
    index_.clear();
    pendingBytes_ = 0;
    openFiles_ = 0;
    open_ = false;
    if (error)
        std::rethrow_exception(error);
}

void
HistorySegmentStore::abandon()
{
    std::lock_guard lock(mutex_);
    segments_.clear();
    index_.clear();
    pendingBytes_ = 0;
    openFiles_ = 0;
    dirNeedsSync_ = false;
    open_ = false;
}

HistorySegmentStore::Segment&
HistorySegmentStore::segmentFor(std::uint32_t first)
{
    auto it = segments_.find(first);
    if (it != segments_.end())
        return it->second;

    // Open first: a failed open must not leave a segment without a file.
    auto const path = segmentPath(first);
    bool const existed = boost::filesystem::exists(path);
    Segment seg;
    evict(first);
    seg.file.open(path);
    ++openFiles_;
    try
    {
        seg.written = seg.file.size();
    }
    catch (...)
    {
        closeHandle(seg);
        throw;
    }
    seg.lastUse = ++useClock_;
    auto& s = segments_.emplace(first, std::move(seg)).first->second;
    if (!existed)
        dirNeedsSync_ = true;
    ++counts_.segmentsCreated;
    return s;
}

bool
HistorySegmentStore::append(
    NodeObjectType type,
    uint256 const& hash,
    Slice data,
    std::uint32_t seq)
{
    std::lock_guard lock(mutex_);
    if (!open_)
        Throw<std::logic_error>("history: append while closed");

    // Every producer should pass the sequence of the ledger an object
    // belongs to. One stored without a sequence may belong to a ledger
    // newer than any seen yet (a ledger being built, whose header comes
    // later), so it goes one full segment past the newest history: kept
    // too long rather than expired while its ledger is still retained.
    auto const recordSeq = seq;
    if (seq == 0)
    {
        ++counts_.unsequenced;
        seq = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            std::uint64_t{maxSeq_} + options_.segmentLedgers,
            std::numeric_limits<std::uint32_t>::max()));
    }
    auto const first = segmentFirst(seq);

    if (auto const it = index_.find(hash);
        it != index_.end() && it->second.segment >= first)
    {
        ++counts_.duplicates;
        return false;
    }

    auto& seg = segmentFor(first);

    std::uint8_t hdr[recordHeaderSize];
    put32(hdr, recordMagic);
    put32(hdr + 4, static_cast<std::uint32_t>(type));
    put32(hdr + 8, recordSeq);
    put32(hdr + 12, static_cast<std::uint32_t>(data.size()));
    std::memcpy(hdr + 24, hash.data(), 32);
    put64(hdr + checkAt, checksum(hdr, data.data(), data.size()));

    std::uint64_t const offset = seg.written + seg.pending.size();
    seg.pending.append(reinterpret_cast<char const*>(hdr), recordHeaderSize);
    seg.pending.append(reinterpret_cast<char const*>(data.data()), data.size());
    pendingBytes_ += recordHeaderSize + data.size();

    // A newer copy replaces the index entry; the old segment keeps its
    // copy until it expires.
    index_[hash] = Loc{offset, first, static_cast<std::uint32_t>(data.size())};
    seg.keys.push_back(hash);
    // Only real sequences advance the newest history.
    maxSeq_ = std::max(maxSeq_, recordSeq);
    ++counts_.records;

    if (pendingBytes_ >= options_.maxPendingBytes)
    {
        for (auto& [f, s] : segments_)
            writePending(f, s);
    }
    return true;
}

void
HistorySegmentStore::writePending(std::uint32_t first, Segment& seg)
{
    if (seg.pending.empty())
        return;
    handle(first, seg)
        .write(seg.pending.data(), seg.pending.size(), seg.written, io_);
    seg.written += seg.pending.size();
    pendingBytes_ -= seg.pending.size();
    seg.pending.clear();
    seg.pending.shrink_to_fit();
    seg.needsSync = true;
}

void
HistorySegmentStore::flush()
{
    std::lock_guard lock(mutex_);
    if (!open_)
        return;
    flushLocked();
    ++counts_.flushes;
}

void
HistorySegmentStore::flushLocked()
{
    for (auto& [first, seg] : segments_)
    {
        writePending(first, seg);
        if (seg.needsSync)
        {
            handle(first, seg).sync(options_.syncMode, io_);
            seg.needsSync = false;
        }
    }
    // A new segment's name must be durable before the state commit that
    // follows a flush can depend on the transaction trees in it.
    if (dirNeedsSync_)
    {
        flat::syncDirectory(options_.path, options_.syncMode, io_);
        dirNeedsSync_ = false;
    }
}

std::shared_ptr<NodeObject>
HistorySegmentStore::read(Loc const& loc, uint256 const& hash) const
{
    auto const it = segments_.find(loc.segment);
    if (it == segments_.end())
        return {};
    auto& seg = it->second;

    std::uint8_t hdr[recordHeaderSize];
    Blob data(loc.len);
    if (loc.offset >= seg.written)
    {
        auto const at = loc.offset - seg.written;
        std::memcpy(hdr, seg.pending.data() + at, recordHeaderSize);
        if (loc.len)
            std::memcpy(
                data.data(),
                seg.pending.data() + at + recordHeaderSize,
                loc.len);
    }
    else
    {
        // Fetches also run on the async reader threads: an I/O error such
        // as EIO is reported as a miss rather than allowed to escape.
        try
        {
            auto& file = handle(loc.segment, seg);
            if (file.read(hdr, recordHeaderSize, loc.offset) !=
                    recordHeaderSize ||
                file.read(
                    data.data(), loc.len, loc.offset + recordHeaderSize) !=
                    loc.len)
            {
                JLOG(j_.error()) << "history: short read of " << hash;
                return {};
            }
        }
        catch (std::exception const& e)
        {
            JLOG(j_.error())
                << "history: cannot read " << hash << ": " << e.what();
            return {};
        }
    }

    if (checksum(hdr, data.data(), loc.len) != get64(hdr + checkAt) ||
        std::memcmp(hdr + 24, hash.data(), 32) != 0)
    {
        JLOG(j_.error()) << "history: corrupt record for " << hash;
        return {};
    }
    return NodeObject::createObject(
        static_cast<NodeObjectType>(get32(hdr + 4)), std::move(data), hash);
}

std::shared_ptr<NodeObject>
HistorySegmentStore::fetch(uint256 const& hash) const
{
    std::lock_guard lock(mutex_);
    auto const it = index_.find(hash);
    if (it == index_.end())
        return {};
    return read(it->second, hash);
}

bool
HistorySegmentStore::contains(uint256 const& hash, std::uint32_t seq) const
{
    std::lock_guard lock(mutex_);
    auto const it = index_.find(hash);
    return it != index_.end() && it->second.segment >= segmentFirst(seq);
}

std::size_t
HistorySegmentStore::expireBefore(std::uint32_t seq)
{
    namespace fs = boost::filesystem;
    std::lock_guard lock(mutex_);
    std::size_t removed = 0;
    for (auto it = segments_.begin(); it != segments_.end();)
    {
        auto const first = it->first;
        if (std::uint64_t{first} + options_.segmentLedgers > seq)
            break;

        auto& seg = it->second;
        auto const path = segmentPath(first);
        boost::system::error_code ec;
        fs::remove(path, ec);
        if (ec)
        {
            boost::system::error_code existsEc;
            if (fs::exists(path, existsEc) || existsEc)
            {
                // Keep everything so the next expiry retries the unlink.
                JLOG(j_.error()) << "history: cannot remove " << path << ": "
                                 << ec.message();
                ++it;
                continue;
            }
        }
        for (auto const& key : seg.keys)
        {
            auto const found = index_.find(key);
            if (found != index_.end() && found->second.segment == first)
                index_.erase(found);
        }
        pendingBytes_ -= seg.pending.size();
        auto const bytes = seg.written;
        closeHandle(seg);
        ++removed;
        ++counts_.segmentsUnlinked;
        counts_.bytesUnlinked += bytes;
        it = segments_.erase(it);
    }
    if (removed)
    {
        JLOG(j_.debug()) << "history: unlinked " << removed
                         << " segments before ledger " << seq;
    }
    return removed;
}

std::vector<std::uint32_t>
HistorySegmentStore::segments() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::uint32_t> v;
    v.reserve(segments_.size());
    for (auto const& [first, seg] : segments_)
        v.push_back(first);
    return v;
}

void
HistorySegmentStore::forEach(
    std::function<void(std::shared_ptr<NodeObject>)> const& f) const
{
    std::lock_guard lock(mutex_);
    for (auto const& [hash, loc] : index_)
    {
        if (auto obj = read(loc, hash))
            f(std::move(obj));
    }
}

std::size_t
HistorySegmentStore::pendingBytes() const
{
    std::lock_guard lock(mutex_);
    return pendingBytes_;
}

HistorySegmentStore::Stats
HistorySegmentStore::stats() const
{
    Stats s;
    {
        std::lock_guard lock(mutex_);
        s = counts_;
        s.bytesWritten = io_.bytesWritten;
        s.writeCalls = io_.writeCalls;
        s.syncCalls = io_.syncCalls;
        s.liveSegments = segments_.size();
        s.indexedObjects = index_.size();
        s.openFiles = openFiles_;
    }
    // The directory walk needs no lock; fetches should not wait for it.
    s.allocatedBytes = flat::allocatedBytes(options_.path);
    return s;
}

}  // namespace NodeStore
}  // namespace ripple
