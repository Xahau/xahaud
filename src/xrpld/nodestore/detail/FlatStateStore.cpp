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

#include <xrpld/nodestore/detail/FlatStateStore.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>

namespace ripple {
namespace NodeStore {

static_assert(
    std::endian::native == std::endian::little,
    "flat state files are little-endian");

namespace {

constexpr std::uint32_t slotMagic = 0x544f4c53;  // "SLOT"
constexpr std::uint32_t walMagic = 0x4c415746;   // "FWAL"
constexpr std::uint32_t metaMagic = 0x54454d46;  // "FMET"
constexpr std::uint32_t metaVersion = 1;
constexpr std::uint32_t slotLive = 1;
constexpr std::size_t walFixedSize = 32;
constexpr std::size_t metaFixedSize = 24;
constexpr std::size_t scanChunk = std::size_t{4} << 20;

char const* const metaName = "state.meta";
char const* const metaTmpName = "state.meta.tmp";
char const* const walName = "state.wal";
// Siblings of the store directory used to publish a bulk load.
char const* const stagingSuffix = ".bulk";
char const* const oldSuffix = ".old";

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

// Checksum of a record whose 8-byte check field sits at checkAt. The field
// is hashed as zero.
std::uint64_t
checksum(std::uint8_t const* p, std::size_t size, std::size_t checkAt)
{
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    XXH3_64bits_update(&state, p, checkAt);
    std::uint64_t const zero = 0;
    XXH3_64bits_update(&state, &zero, sizeof(zero));
    XXH3_64bits_update(&state, p + checkAt + 8, size - checkAt - 8);
    return XXH3_64bits_digest(&state);
}

// Slot header layout (FlatStateStore::slotHeaderSize bytes):
//   0 magic  4 flags  8 len  12 seq  16 check  24 key[32]
struct SlotView
{
    std::uint32_t flags;
    std::uint32_t len;
    std::uint32_t seq;
    uint256 key;
};

// Parse and verify the slot at p, of which avail bytes are present.
std::optional<SlotView>
parseSlot(std::uint8_t const* p, std::size_t avail)
{
    constexpr auto hdr = FlatStateStore::slotHeaderSize;
    if (avail < hdr || get32(p) != slotMagic)
        return std::nullopt;
    SlotView v;
    v.flags = get32(p + 4);
    v.len = get32(p + 8);
    v.seq = get32(p + 12);
    if (v.flags != slotLive || v.len > avail - hdr)
        return std::nullopt;
    if (checksum(p, hdr + v.len, 16) != get64(p + 16))
        return std::nullopt;
    std::memcpy(v.key.data(), p + 24, 32);
    return v;
}

}  // namespace

std::vector<std::uint32_t> const&
FlatStateStore::sizeClasses()
{
    static std::vector<std::uint32_t> const classes = [] {
        // 128, 192, 256, 384, ... 16 MiB: at most a third of a slot wasted.
        std::vector<std::uint32_t> v;
        constexpr std::uint32_t largest = std::uint32_t{16} << 20;
        for (std::uint32_t s = 128; s <= largest; s *= 2)
        {
            v.push_back(s);
            if (s / 2 * 3 <= largest)
                v.push_back(s / 2 * 3);
        }
        return v;
    }();
    return classes;
}

std::optional<std::uint8_t>
FlatStateStore::classFor(std::size_t len)
{
    auto const& classes = sizeClasses();
    auto const need = slotHeaderSize + len;
    auto const it = std::lower_bound(classes.begin(), classes.end(), need);
    if (it == classes.end())
        return std::nullopt;
    return static_cast<std::uint8_t>(it - classes.begin());
}

FlatStateStore::FlatStateStore(Options options, beast::Journal journal)
    : options_(std::move(options)), j_(journal)
{
    if (options_.path.empty())
        Throw<std::runtime_error>("flat state store needs a path");
    if (options_.checkpointCommits == 0)
        Throw<std::runtime_error>("checkpoint_flushes must be at least 1");
}

FlatStateStore::~FlatStateStore()
{
    try
    {
        close();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat state close: " << e.what();
    }
}

std::string
FlatStateStore::file(std::string const& name) const
{
    return (boost::filesystem::path(options_.path) / name).string();
}

std::string
FlatStateStore::siblingPath(char const* suffix) const
{
    auto s = options_.path;
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
    return s + suffix;
}

std::string
FlatStateStore::parentDir() const
{
    auto const parent = boost::filesystem::path(siblingPath("")).parent_path();
    return parent.empty() ? std::string(".") : parent.string();
}

FlatStateStore::Slab&
FlatStateStore::slab(std::uint8_t cls)
{
    auto& s = slabs_[cls];
    if (!s.file.isOpen())
        s.file.open(file("slab-" + std::to_string(s.slotSize) + ".dat"));
    return s;
}

void
FlatStateStore::open()
{
    std::lock_guard lock(mutex_);
    if (open_)
        return;
    openLocked();
}

void
FlatStateStore::recover()
{
    std::lock_guard lock(mutex_);
    closeFiles();
    open_ = false;
    faulted_ = true;
    openLocked();
    JLOG(j_.warn()) << "flat state: recovered " << options_.path
                    << (committedSeq_
                            ? " at ledger " + std::to_string(*committedSeq_)
                            : std::string(" empty"));
}

bool
FlatStateStore::faulted() const
{
    std::lock_guard lock(mutex_);
    return faulted_;
}

void
FlatStateStore::recoverSwap()
{
    namespace fs = boost::filesystem;
    auto const staged = siblingPath(stagingSuffix);
    auto const old = siblingPath(oldSuffix);
    bool const haveStaged = fs::exists(staged);
    bool const haveOld = fs::exists(old);
    if (!haveStaged && !haveOld)
        return;

    if (!fs::exists(options_.path))
    {
        // A crash between the two renames that publish a bulk load: the
        // replacement is complete once it holds a checkpoint.
        std::string from;
        if (haveStaged && fs::exists(fs::path(staged) / metaName))
            from = staged;
        else if (haveOld)
            from = old;
        if (!from.empty())
        {
            JLOG(j_.warn()) << "flat state: restoring " << options_.path
                            << " from " << from;
            fs::rename(from, options_.path);
            flat::syncDirectory(parentDir(), options_.syncMode, metaIo_);
        }
    }

    // Whatever is left is an unpublished load or a replaced store.
    for (auto const& p : {staged, old})
    {
        boost::system::error_code ec;
        if (fs::exists(p, ec))
        {
            JLOG(j_.info()) << "flat state: removing " << p;
            fs::remove_all(p, ec);
            if (ec)
            {
                JLOG(j_.warn()) << "flat state: cannot remove " << p << ": "
                                << ec.message();
            }
        }
    }
}

void
FlatStateStore::openLocked()
{
    if (staging_)
    {
        staging_->abandon();
        staging_.reset();
    }
    // Until this completes the store needs recovery.
    faulted_ = true;
    recoverSwap();
    flat::createDirectories(options_.path, options_.syncMode, metaIo_);

    index_.clear();
    slabs_.clear();
    slabs_.resize(sizeClasses().size());
    for (std::size_t i = 0; i < slabs_.size(); ++i)
        slabs_[i].slotSize = sizeClasses()[i];
    liveBytes_ = 0;
    committedSeq_.reset();
    checkpointSeq_.reset();
    header_.clear();
    commitsSinceCheckpoint_ = 0;
    bulk_ = false;

    readMeta();
    wal_.open(file(walName));
    // A crash between a commit's log append and its sync can leave a
    // complete record that lives only in the page cache. Replay would
    // apply it to the slabs, and a power loss before the checkpoint could
    // then keep those slot changes but drop the record that justifies
    // them, leaving slots that match no ledger header. Make the log
    // durable before anything here writes a slot: scanSlabs() frees
    // duplicate slots and replay rewrites them.
    if (wal_.size() != 0)
        wal_.sync(options_.syncMode, walIo_);
    if (options_.testHook)
        options_.testHook("open.walSynced");
    scanSlabs();
    replayWal();
    if (options_.testHook)
        options_.testHook("open.replayed");

    if (!committedSeq_)
    {
        // Slots without a checkpoint or a log record are what an interrupted
        // bulk load leaves behind; they do not describe any ledger.
        if (!index_.empty())
        {
            JLOG(j_.warn()) << "flat state: discarding " << index_.size()
                            << " entries that belong to no committed ledger";
        }
        clearLocked();
    }
    else if (commitsSinceCheckpoint_)
    {
        // A crash can leave a slot change (such as a freed slot) in the
        // page cache only, and replay skips work that already looks done.
        // Sync every slab, not just the ones replay touched, before the
        // checkpoint retires the log records that would repair them.
        for (auto& s : slabs_)
        {
            if (s.file.isOpen())
                s.dirty = true;
        }
        checkpointLocked();
    }

    faulted_ = false;
    open_ = true;
    JLOG(j_.info()) << "flat state: opened " << options_.path << " with "
                    << index_.size() << " entries"
                    << (committedSeq_
                            ? " at ledger " + std::to_string(*committedSeq_)
                            : std::string{});
}

void
FlatStateStore::close()
{
    std::lock_guard lock(mutex_);
    if (!open_)
        return;
    try
    {
        // An unfinished bulk load never published a checkpoint.
        abortBulkLocked();
        // A faulted store may hold partly applied state: leave it to
        // recovery from the redo log on the next open.
        if (!faulted_ && commitsSinceCheckpoint_)
            checkpointLocked();
    }
    catch (...)
    {
        closeFiles();
        open_ = false;
        throw;
    }
    closeFiles();
    open_ = false;
}

void
FlatStateStore::abandon()
{
    std::lock_guard lock(mutex_);
    if (staging_)
    {
        staging_->abandon();
        staging_.reset();
    }
    closeFiles();
    open_ = false;
    bulk_ = false;
}

void
FlatStateStore::closeFiles()
{
    for (auto& s : slabs_)
        s.file.close();
    wal_.close();
}

bool
FlatStateStore::readMeta()
{
    auto const path = file(metaName);
    if (!boost::filesystem::exists(path))
        return false;

    flat::File f;
    f.open(path);
    auto const size = f.size();
    std::vector<std::uint8_t> buf(size);
    if (size < metaFixedSize || f.read(buf.data(), size, 0) != size ||
        get32(buf.data()) != metaMagic ||
        get32(buf.data() + 4) != metaVersion ||
        metaFixedSize + get32(buf.data() + 12) != size ||
        checksum(buf.data(), size, 16) != get64(buf.data() + 16))
    {
        // Not what an interrupted bulk load leaves (it has no checkpoint at
        // all): treating it as absent would discard every slab.
        Throw<std::runtime_error>(
            "flat state: unreadable checkpoint " + path +
            "; refusing to open (move the state directory aside to start "
            "fresh)");
    }

    checkpointSeq_ = get32(buf.data() + 8);
    committedSeq_ = checkpointSeq_;
    header_.assign(buf.begin() + metaFixedSize, buf.end());
    return true;
}

void
FlatStateStore::writeMeta()
{
    XRPL_ASSERT(committedSeq_, "FlatStateStore::writeMeta : committed");
    std::vector<std::uint8_t> buf(metaFixedSize + header_.size());
    put32(buf.data(), metaMagic);
    put32(buf.data() + 4, metaVersion);
    put32(buf.data() + 8, *committedSeq_);
    put32(buf.data() + 12, static_cast<std::uint32_t>(header_.size()));
    put64(buf.data() + 16, 0);
    if (!header_.empty())
        std::memcpy(buf.data() + metaFixedSize, header_.data(), header_.size());
    put64(buf.data() + 16, checksum(buf.data(), buf.size(), 16));

    auto const tmp = file(metaTmpName);
    {
        flat::File f;
        f.open(tmp);
        f.truncate(0);
        f.write(buf.data(), buf.size(), 0, metaIo_);
        f.sync(options_.syncMode, metaIo_);
    }
    if (std::rename(tmp.c_str(), file(metaName).c_str()) != 0)
        flat::throwErrno("rename", tmp);
    flat::syncDirectory(options_.path, options_.syncMode, metaIo_);
}

void
FlatStateStore::scanSlabs()
{
    std::vector<std::uint8_t> buf;
    for (std::size_t cls = 0; cls < slabs_.size(); ++cls)
    {
        auto& s = slabs_[cls];
        auto const path = file("slab-" + std::to_string(s.slotSize) + ".dat");
        if (!boost::filesystem::exists(path))
            continue;

        s.file.open(path);
        auto const size = s.file.size();
        s.highWater =
            static_cast<std::uint32_t>((size + s.slotSize - 1) / s.slotSize);

        std::uint32_t const perChunk =
            std::max<std::uint32_t>(1, scanChunk / s.slotSize);
        buf.resize(std::size_t{perChunk} * s.slotSize);

        for (std::uint32_t first = 0; first < s.highWater; first += perChunk)
        {
            auto const got = s.file.read(
                buf.data(), buf.size(), std::uint64_t{first} * s.slotSize);
            for (std::uint32_t i = 0; i < perChunk && first + i < s.highWater;
                 ++i)
            {
                std::uint32_t const slot = first + i;
                std::size_t const at = std::size_t{i} * s.slotSize;
                std::size_t const avail =
                    at < got ? std::min<std::size_t>(s.slotSize, got - at) : 0;
                auto const v = parseSlot(buf.data() + at, avail);
                if (!v)
                {
                    s.free.push_back(slot);
                    continue;
                }

                Loc const loc{
                    slot, v->len, v->seq, static_cast<std::uint8_t>(cls)};
                auto [it, inserted] = index_.try_emplace(v->key, loc);
                if (!inserted)
                {
                    // A crash between writing a relocated entry and freeing
                    // its old slot leaves two copies; the newer one wins and
                    // the other is freed on disk so it can never resurface.
                    if (it->second.seq <= v->seq)
                    {
                        liveBytes_ -= it->second.len;
                        auto const old = it->second;
                        it->second = loc;
                        liveBytes_ += loc.len;
                        freeSlot(old.cls, old.slot);
                    }
                    else
                    {
                        freeSlot(static_cast<std::uint8_t>(cls), slot);
                    }
                    continue;
                }
                liveBytes_ += v->len;
            }
        }
        // Reuse low slots first.
        std::sort(s.free.begin(), s.free.end(), std::greater<>());
    }
}

void
FlatStateStore::replayWal()
{
    auto const size = wal_.size();
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> rec;

    while (offset + walFixedSize <= size)
    {
        std::uint8_t fixed[walFixedSize];
        if (wal_.read(fixed, walFixedSize, offset) != walFixedSize ||
            get32(fixed) != walMagic)
            break;
        auto const payload = get64(fixed + 16);
        if (payload > size - offset - walFixedSize)
            break;
        rec.resize(walFixedSize + payload);
        if (wal_.read(rec.data(), rec.size(), offset) != rec.size() ||
            checksum(rec.data(), rec.size(), 24) != get64(rec.data() + 24))
            break;

        std::uint32_t const seq = get32(rec.data() + 4);
        std::uint32_t const count = get32(rec.data() + 8);
        std::uint32_t const headerLen = get32(rec.data() + 12);
        std::uint8_t const* p = rec.data() + walFixedSize;
        std::uint8_t const* const end = rec.data() + rec.size();

        bool const apply = !checkpointSeq_ || seq > *checkpointSeq_;
        if (apply)
        {
            if (headerLen > static_cast<std::size_t>(end - p))
                break;
            header_.assign(p, p + headerLen);
            p += headerLen;
            for (std::uint32_t i = 0; i < count; ++i)
            {
                if (end - p < 37)
                    Throw<std::runtime_error>("flat state: corrupt log record");
                bool const erasing = *p != 0;
                uint256 key;
                std::memcpy(key.data(), p + 1, 32);
                std::uint32_t const len = get32(p + 33);
                p += 37;
                if (len > static_cast<std::size_t>(end - p))
                    Throw<std::runtime_error>("flat state: corrupt log record");
                if (erasing)
                    erase(key);
                else
                    put(key, Slice(p, len), seq);
                p += len;
            }
            committedSeq_ = seq;
            ++commitsSinceCheckpoint_;
            ++counts_.walRecordsReplayed;
        }
        offset += rec.size();
    }

    if (offset != size)
    {
        JLOG(j_.warn()) << "flat state: dropping " << (size - offset)
                        << " bytes of incomplete redo log";
        wal_.truncate(offset);
    }
    walSize_ = offset;
}

std::uint32_t
FlatStateStore::allocate(std::uint8_t cls)
{
    auto& s = slab(cls);
    if (!s.free.empty())
    {
        auto const slot = s.free.back();
        s.free.pop_back();
        return slot;
    }
    if (s.highWater == std::numeric_limits<std::uint32_t>::max())
        Throw<std::runtime_error>("flat state: slab is full");
    return s.highWater++;
}

void
FlatStateStore::writeSlot(
    std::uint8_t cls,
    std::uint32_t slot,
    uint256 const& key,
    Slice data,
    std::uint32_t seq)
{
    thread_local std::vector<std::uint8_t> buf;
    buf.resize(slotHeaderSize + data.size());
    auto* p = buf.data();
    put32(p, slotMagic);
    put32(p + 4, slotLive);
    put32(p + 8, static_cast<std::uint32_t>(data.size()));
    put32(p + 12, seq);
    put64(p + 16, 0);
    std::memcpy(p + 24, key.data(), 32);
    if (!data.empty())
        std::memcpy(p + slotHeaderSize, data.data(), data.size());
    put64(p + 16, checksum(p, buf.size(), 16));

    auto& s = slab(cls);
    s.file.write(p, buf.size(), std::uint64_t{slot} * s.slotSize, slabIo_);
    s.dirty = true;
}

void
FlatStateStore::freeSlot(std::uint8_t cls, std::uint32_t slot)
{
    std::uint8_t hdr[slotHeaderSize] = {};
    put32(hdr, slotMagic);
    put64(hdr + 16, checksum(hdr, slotHeaderSize, 16));
    auto& s = slab(cls);
    s.file.write(
        hdr, slotHeaderSize, std::uint64_t{slot} * s.slotSize, slabIo_);
    s.dirty = true;
    s.free.push_back(slot);
}

void
FlatStateStore::put(uint256 const& key, Slice data, std::uint32_t seq)
{
    auto const cls = classFor(data.size());
    if (!cls)
        Throw<std::runtime_error>(
            "flat state: entry of " + std::to_string(data.size()) +
            " bytes is too large");
    auto const len = static_cast<std::uint32_t>(data.size());

    auto it = index_.find(key);
    if (it != index_.end())
    {
        liveBytes_ -= it->second.len;
        if (it->second.cls == *cls)
        {
            writeSlot(*cls, it->second.slot, key, data, seq);
            it->second.len = len;
            it->second.seq = seq;
            ++counts_.inPlaceWrites;
        }
        else
        {
            freeSlot(it->second.cls, it->second.slot);
            auto const slot = allocate(*cls);
            writeSlot(*cls, slot, key, data, seq);
            it->second = Loc{slot, len, seq, *cls};
            ++counts_.relocations;
        }
    }
    else
    {
        auto const slot = allocate(*cls);
        writeSlot(*cls, slot, key, data, seq);
        index_.emplace(key, Loc{slot, len, seq, *cls});
        ++counts_.inserts;
    }
    liveBytes_ += len;
}

void
FlatStateStore::erase(uint256 const& key)
{
    auto it = index_.find(key);
    if (it == index_.end())
        return;
    freeSlot(it->second.cls, it->second.slot);
    liveBytes_ -= it->second.len;
    index_.erase(it);
    ++counts_.erases;
}

void
FlatStateStore::commit(
    std::vector<Op> const& ops,
    std::uint32_t seq,
    Slice header)
{
    std::lock_guard lock(mutex_);
    if (!open_ || bulk_)
        Throw<std::logic_error>("flat state: commit while not open");
    if (faulted_)
        Throw<std::runtime_error>(
            "flat state: an earlier commit failed; the store must be "
            "recovered first");
    if (committedSeq_ && seq <= *committedSeq_)
        Throw<std::logic_error>(
            "flat state: commit of ledger " + std::to_string(seq) +
            " does not follow " + std::to_string(*committedSeq_));

    std::size_t payload = header.size();
    for (auto const& op : ops)
    {
        // Rejected before it is logged: replay would hit it on every open.
        if (!op.erase && !classFor(op.data.size()))
            Throw<std::runtime_error>(
                "flat state: entry of " + std::to_string(op.data.size()) +
                " bytes is too large");
        payload += 37 + (op.erase ? 0 : op.data.size());
    }

    std::vector<std::uint8_t> rec(walFixedSize + payload);
    auto* p = rec.data();
    put32(p, walMagic);
    put32(p + 4, seq);
    put32(p + 8, static_cast<std::uint32_t>(ops.size()));
    put32(p + 12, static_cast<std::uint32_t>(header.size()));
    put64(p + 16, payload);
    put64(p + 24, 0);
    p += walFixedSize;
    if (!header.empty())
        std::memcpy(p, header.data(), header.size());
    p += header.size();
    for (auto const& op : ops)
    {
        *p = op.erase ? 1 : 0;
        std::memcpy(p + 1, op.key.data(), 32);
        auto const len =
            static_cast<std::uint32_t>(op.erase ? 0 : op.data.size());
        put32(p + 33, len);
        p += 37;
        if (len)
            std::memcpy(p, op.data.data(), len);
        p += len;
    }
    put64(rec.data() + 24, checksum(rec.data(), rec.size(), 24));

    try
    {
        // The log record is durable before any slot changes, so a torn
        // slot is always repaired by replay.
        wal_.write(rec.data(), rec.size(), walSize_, walIo_);
        walSize_ += rec.size();
        wal_.sync(options_.syncMode, walIo_);

        for (auto const& op : ops)
        {
            if (op.erase)
                erase(op.key);
            else
                put(op.key, op.data, seq);
        }

        committedSeq_ = seq;
        header_.assign(header.begin(), header.end());
        ++counts_.commits;

        if (++commitsSinceCheckpoint_ >= options_.checkpointCommits ||
            walSize_ >= options_.walMaxBytes)
            checkpointLocked();
    }
    catch (...)
    {
        // The log may hold a record the slots only partly reflect (or one
        // that is not durable), while committedSeq_ still names the old
        // ledger. A later delta against that ledger could then checkpoint
        // mixed state, so nothing more is accepted until recover().
        faulted_ = true;
        JLOG(j_.error()) << "flat state: commit of ledger " << seq
                         << " failed; refusing commits until recovered";
        throw;
    }
}

void
FlatStateStore::beginBulk(std::uint32_t seq)
{
    std::lock_guard lock(mutex_);
    if (!open_ || bulk_)
        Throw<std::logic_error>("flat state: bulk load while not open");
    if (faulted_)
        Throw<std::runtime_error>(
            "flat state: an earlier commit failed; the store must be "
            "recovered first");

    if (!committedSeq_)
    {
        // Nothing to lose: load in place.
        clearLocked();
        bulk_ = true;
        bulkSeq_ = seq;
        return;
    }

    // Build the replacement beside the committed ledger, which stays
    // intact until endBulk() publishes the replacement.
    auto o = options_;
    o.path = siblingPath(stagingSuffix);
    o.testHook = nullptr;
    boost::filesystem::remove_all(o.path);
    auto staging = std::make_unique<FlatStateStore>(std::move(o), j_);
    staging->open();
    staging->beginBulk(seq);
    staging_ = std::move(staging);
    bulk_ = true;
    bulkSeq_ = seq;
}

void
FlatStateStore::bulkPut(uint256 const& key, Slice data)
{
    std::lock_guard lock(mutex_);
    if (!bulk_)
        Throw<std::logic_error>("flat state: bulkPut outside a bulk load");
    if (staging_)
        staging_->bulkPut(key, data);
    else
        put(key, data, bulkSeq_);
}

void
FlatStateStore::endBulk(Slice header)
{
    std::lock_guard lock(mutex_);
    if (!bulk_)
        Throw<std::logic_error>("flat state: endBulk outside a bulk load");

    if (staging_)
    {
        // Until this returns the previous ledger is untouched; a failure
        // leaves the load to abortBulk().
        staging_->endBulk(header);
        try
        {
            // Once the replacement is published bulk_ is cleared, so
            // neither abortBulk() nor close() can discard it.
            publishStagingLocked();
        }
        catch (...)
        {
            faulted_ = true;
            throw;
        }
    }
    else
    {
        committedSeq_ = bulkSeq_;
        header_.assign(header.begin(), header.end());
        bulk_ = false;
        commitsSinceCheckpoint_ = 1;
        try
        {
            checkpointLocked();
        }
        catch (...)
        {
            faulted_ = true;
            throw;
        }
    }
    bulk_ = false;
    ++counts_.bulkLoads;
}

void
FlatStateStore::publishStagingLocked()
{
    namespace fs = boost::filesystem;
    auto& st = *staging_;
    {
        std::lock_guard stagingLock(st.mutex_);
        st.closeFiles();
        st.open_ = false;
    }
    closeFiles();

    // Each step leaves a directory that open() recognizes: before the
    // first rename the old store, after it the synced replacement.
    auto const old = siblingPath(oldSuffix);
    fs::remove_all(old);
    fs::rename(options_.path, old);
    fs::rename(st.options_.path, options_.path);

    // Published: the replacement is now the committed store. Whatever
    // fails below leaves it in place for recover().
    bulk_ = false;

    // Adopt the replacement's index; its slot positions are unchanged.
    slabs_ = std::move(st.slabs_);
    index_ = std::move(st.index_);
    liveBytes_ = st.liveBytes_;
    committedSeq_ = st.committedSeq_;
    checkpointSeq_ = st.checkpointSeq_;
    header_ = std::move(st.header_);
    commitsSinceCheckpoint_ = 0;
    walSize_ = 0;
    auto add = [](flat::IoCounters& to, flat::IoCounters const& from) {
        to.bytesWritten += from.bytesWritten.load();
        to.writeCalls += from.writeCalls.load();
        to.syncCalls += from.syncCalls.load();
    };
    add(slabIo_, st.slabIo_);
    add(walIo_, st.walIo_);
    add(metaIo_, st.metaIo_);
    counts_.inserts += st.counts_.inserts;
    counts_.checkpoints += st.counts_.checkpoints;
    staging_.reset();

    flat::syncDirectory(parentDir(), options_.syncMode, metaIo_);
    boost::system::error_code ec;
    fs::remove_all(old, ec);
    if (ec)
    {
        JLOG(j_.warn()) << "flat state: cannot remove " << old << ": "
                        << ec.message();
    }

    for (auto& s : slabs_)
    {
        auto const path = file("slab-" + std::to_string(s.slotSize) + ".dat");
        if (fs::exists(path))
            s.file.open(path);
    }
    wal_.open(file(walName));
}

void
FlatStateStore::abortBulk()
{
    std::lock_guard lock(mutex_);
    abortBulkLocked();
}

void
FlatStateStore::abortBulkLocked()
{
    if (!bulk_)
        return;
    bulk_ = false;
    if (staging_)
    {
        auto const path = staging_->path();
        staging_.reset();
        boost::system::error_code ec;
        boost::filesystem::remove_all(path, ec);
        JLOG(j_.warn()) << "flat state: discarded unfinished bulk load of "
                        << "ledger " << bulkSeq_;
    }
    else
    {
        clearLocked();
        faulted_ = false;
    }
}

void
FlatStateStore::checkpoint()
{
    std::lock_guard lock(mutex_);
    if (open_ && !bulk_ && !faulted_)
        checkpointLocked();
}

void
FlatStateStore::checkpointLocked()
{
    if (!committedSeq_ || !commitsSinceCheckpoint_)
        return;
    for (auto& s : slabs_)
    {
        if (s.dirty && s.file.isOpen())
        {
            s.file.sync(options_.syncMode, slabIo_);
            s.dirty = false;
        }
    }
    writeMeta();
    checkpointSeq_ = committedSeq_;
    if (walSize_)
    {
        // Records at or below the checkpoint are skipped by replay, so the
        // truncation itself need not be synced.
        wal_.truncate(0);
        walSize_ = 0;
    }
    commitsSinceCheckpoint_ = 0;
    ++counts_.checkpoints;
}

void
FlatStateStore::clear()
{
    std::lock_guard lock(mutex_);
    clearLocked();
    // A complete clear leaves a consistent, empty store.
    faulted_ = false;
}

void
FlatStateStore::clearLocked()
{
    namespace fs = boost::filesystem;
    bool const dirExists = fs::exists(options_.path);
    try
    {
        // The checkpoint goes first: slots without one never come back.
        fs::remove(file(metaName));
        fs::remove(file(metaTmpName));
        if (dirExists)
            flat::syncDirectory(options_.path, options_.syncMode, metaIo_);
        // Then the redo log, durably: if slab unlinks reached the disk before
        // its truncation, replay would rebuild a ledger from one delta.
        if (wal_.isOpen())
        {
            wal_.truncate(0);
            wal_.sync(options_.syncMode, walIo_);
        }
        else if (fs::remove(file(walName)) && dirExists)
        {
            flat::syncDirectory(options_.path, options_.syncMode, metaIo_);
        }
        walSize_ = 0;
        auto const& classes = sizeClasses();
        for (std::size_t i = 0; i < classes.size(); ++i)
        {
            if (i < slabs_.size())
            {
                auto& s = slabs_[i];
                s.file.close();
                s.highWater = 0;
                s.free.clear();
                s.dirty = false;
            }
            fs::remove(file("slab-" + std::to_string(classes[i]) + ".dat"));
        }
        // A slab that survived a crash would be scanned back in under
        // whatever ledger is committed next.
        if (dirExists)
            flat::syncDirectory(options_.path, options_.syncMode, metaIo_);
    }
    catch (...)
    {
        // Memory may describe files that are gone: refuse commits until
        // recover() or a complete clear.
        faulted_ = true;
        throw;
    }
    index_.clear();
    liveBytes_ = 0;
    committedSeq_.reset();
    checkpointSeq_.reset();
    header_.clear();
    commitsSinceCheckpoint_ = 0;
}

std::optional<std::uint32_t>
FlatStateStore::committedSeq() const
{
    std::lock_guard lock(mutex_);
    return committedSeq_;
}

Blob
FlatStateStore::committedHeader() const
{
    std::lock_guard lock(mutex_);
    return header_;
}

std::size_t
FlatStateStore::size() const
{
    std::lock_guard lock(mutex_);
    return index_.size();
}

bool
FlatStateStore::fetch(uint256 const& key, Blob& out) const
{
    std::lock_guard lock(mutex_);
    auto const it = index_.find(key);
    if (it == index_.end())
        return false;
    auto const& s = slabs_[it->second.cls];
    std::vector<std::uint8_t> buf(slotHeaderSize + it->second.len);
    auto const got = s.file.read(
        buf.data(), buf.size(), std::uint64_t{it->second.slot} * s.slotSize);
    auto const v = parseSlot(buf.data(), got);
    if (!v || v->key != key)
        Throw<std::runtime_error>(
            "flat state: corrupt slot for " + to_string(key));
    out.assign(buf.begin() + slotHeaderSize, buf.end());
    return true;
}

void
FlatStateStore::forEach(
    std::function<void(uint256 const&, Slice)> const& f) const
{
    std::lock_guard lock(mutex_);
    std::vector<std::uint8_t> buf;
    for (std::size_t cls = 0; cls < slabs_.size(); ++cls)
    {
        auto const& s = slabs_[cls];
        if (!s.highWater || !s.file.isOpen())
            continue;
        std::uint32_t const perChunk =
            std::max<std::uint32_t>(1, scanChunk / s.slotSize);
        buf.resize(std::size_t{perChunk} * s.slotSize);
        for (std::uint32_t first = 0; first < s.highWater; first += perChunk)
        {
            auto const got = s.file.read(
                buf.data(), buf.size(), std::uint64_t{first} * s.slotSize);
            for (std::uint32_t i = 0; i < perChunk && first + i < s.highWater;
                 ++i)
            {
                std::size_t const at = std::size_t{i} * s.slotSize;
                if (at + slotHeaderSize > got)
                    break;
                auto const* p = buf.data() + at;
                if (get32(p) != slotMagic || get32(p + 4) != slotLive)
                    continue;
                uint256 key;
                std::memcpy(key.data(), p + 24, 32);
                auto const it = index_.find(key);
                if (it == index_.end() || it->second.cls != cls ||
                    it->second.slot != first + i ||
                    at + slotHeaderSize + it->second.len > got)
                    continue;
                f(key, Slice(p + slotHeaderSize, it->second.len));
            }
        }
    }
}

FlatStateStore::Stats
FlatStateStore::stats() const
{
    Stats s;
    {
        std::lock_guard lock(mutex_);
        s = counts_;
        s.slabBytesWritten = slabIo_.bytesWritten;
        s.walBytesWritten = walIo_.bytesWritten;
        s.metaBytesWritten = metaIo_.bytesWritten;
        s.writeCalls =
            slabIo_.writeCalls + walIo_.writeCalls + metaIo_.writeCalls;
        s.syncCalls = slabIo_.syncCalls + walIo_.syncCalls + metaIo_.syncCalls;
        s.walSyncCalls = walIo_.syncCalls;
        s.liveObjects = index_.size();
        s.liveBytes = liveBytes_;
    }
    // The directory walk needs no lock; fetches should not wait for it.
    s.allocatedBytes = flat::allocatedBytes(options_.path);
    return s;
}

}  // namespace NodeStore
}  // namespace ripple
