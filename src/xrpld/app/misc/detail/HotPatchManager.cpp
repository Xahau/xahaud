//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
    Copyright (c) 2026 XRPL-Labs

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

#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/AmendmentTable.h>
#include <xrpld/app/misc/HotPatchCore.h>
#include <xrpld/app/misc/HotPatchManager.h>
#include <xrpld/app/tx/detail/HotPatch.h>
#include <xrpld/core/Config.h>
#include <xrpld/shamap/SHAMap.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SystemParameters.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/digest.h>

#include <boost/algorithm/string/predicate.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#if XAHAU_HOTPATCH
#include <link.h>
#endif

namespace ripple {

static_assert(hotpatch::siteBytes == hotpatch::core::siteBytes);
static_assert(hotpatch::maxSites == hotpatch::core::maxSites);
static_assert(hotpatch::maxImageSpan == hotpatch::core::maxImageSpan);
static_assert(hotpatch::blobNoEhFrame == hotpatch::core::noEhFrame);

namespace {

std::atomic<bool> restartRequested_{false};

// How close to the earliest possible activation of a patch that enables an
// amendment this server lets itself get before it gives up applying the
// patch to the running process.
constexpr std::uint32_t deadlineMargin = 32;

// How long a validated ledger waits for a patch whose amendment that very
// ledger has already enabled.
constexpr std::chrono::seconds lateWait{20};

#if XAHAU_HOTPATCH
int
hashImage(struct dl_phdr_info* info, size_t, void* data)
{
    auto& h = *static_cast<sha512_half_hasher*>(data);
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        auto const& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_W))
            continue;
        // x86-64: the host is little endian
        std::uint64_t const head[2] = {ph.p_vaddr, ph.p_filesz};
        h(head, sizeof(head));
        h(reinterpret_cast<void const*>(info->dlpi_addr + ph.p_vaddr),
          ph.p_filesz);
    }
    // The first object is the program itself. Stop there.
    return 1;
}
#endif

/** SHA512-half over the read-only load segments of this process's image.

    Each segment contributes its virtual address and file size, as 64 bit
    little endian integers, and then its bytes. Read-only segments are not
    relocated, so the bytes in memory are the bytes in the file, and
    bin/hotpatch/hpbuild.py computes the same value from the file.

    Must be called before any patch is applied.
*/
uint256
computeImageID()
{
#if XAHAU_HOTPATCH
    sha512_half_hasher h;
    h("XHPI", 4);
    dl_iterate_phdr(&hashImage, &h);
    return static_cast<uint256>(h);
#else
    return uint256{};
#endif
}

/** A checked blob in the form the core takes. Owns what the core's Payload
    points at. */
struct Decoded
{
    Blob blob;
    std::vector<hotpatch::core::PayloadSite> sites;
    std::vector<std::uint32_t> fixups;
    hotpatch::core::Payload payload;
};

std::shared_ptr<Decoded const>
decodeBlob(Blob&& blob, uint256 const& imageID, beast::Journal j)
{
    auto d = std::make_shared<Decoded>();
    d->blob = std::move(blob);

    auto const [view, error] = hotpatch::checkBlob(makeSlice(d->blob), imageID);
    if (error != hotpatch::BlobError::none)
    {
        JLOG(j.error()) << "Hot patch blob rejected: "
                        << hotpatch::to_string(error);
        return {};
    }

    auto const& h = view.header;
    d->sites.reserve(h.siteCount);
    for (std::size_t i = 0; i < h.siteCount; ++i)
    {
        auto const s = view.site(i);
        d->sites.push_back({s.siteOffset, s.funcSize, s.target});
    }
    d->fixups.reserve(h.fixupCount);
    for (std::size_t i = 0; i < h.fixupCount; ++i)
        d->fixups.push_back(view.fixup(i));

    auto& p = d->payload;
    p.immediate = (h.flags & hotpatch::blobImmediate) != 0;
    p.arenaOffset = h.arenaOffset;
    p.codeSize = h.codeSize;
    p.textSize = h.textSize;
    p.dataSize = h.dataSize;
    p.bssSize = h.bssSize;
    p.ehFrameOffset = h.ehFrameOffset;
    p.code = view.code;
    p.data = view.data;
    p.sites = d->sites.data();
    p.siteCount = d->sites.size();
    p.fixups = d->fixups.data();
    p.fixupCount = d->fixups.size();
    return d;
}

class HotPatchManagerImpl final : public HotPatchManager
{
    struct Job
    {
        uint256 patchID;
        std::shared_ptr<Decoded const> decoded;
        std::vector<uint256> amendments;
        // The ledger by which the patch must be applied, if it enables an
        // amendment.
        std::optional<LedgerIndex> deadline;
        unsigned attempts = 0;
        hotpatch::core::Status last = hotpatch::core::Status::ok;
    };

    Application& app_;
    Setup const setup_;
    beast::Journal const j_;

    uint256 imageID_;
    bool usable_ = false;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    std::thread thread_;
    bool stopping_ = false;

    std::set<uint256> accepted_;
    std::shared_ptr<Job> pending_;
    // The patch this process is running, and the amendments it brought.
    std::optional<uint256> applied_;
    // Patches that cannot be applied to this process at all.
    std::set<uint256> failed_;
    // Patches that can only be applied by a process that has just started.
    std::set<uint256> needRestart_;
    // Patches refused by policy, so that each is only logged once.
    std::set<uint256> refused_;
    hotpatch::core::Stats lastStats_;

public:
    HotPatchManagerImpl(Application& app, Setup const& setup, beast::Journal j)
        : app_(app), setup_(setup), j_(j), accepted_(setup.accepted)
    {
    }

    ~HotPatchManagerImpl() override
    {
        stop();
    }

    void
    start() override
    {
        if (setup_.mode == Mode::off)
        {
            JLOG(j_.info()) << "Hot patching is off.";
            return;
        }

        if (!hotpatch::core::supported())
        {
            JLOG(j_.warn())
                << "[hotpatch] is configured, but this xahaud was not built "
                   "with the hot patch layout (-Dhotpatch=ON). No patch "
                   "will be applied.";
            return;
        }

        if (!hotpatch::core::init())
        {
            JLOG(j_.error()) << "The hot patch core could not be "
                                "initialised. No patch will be applied.";
            return;
        }

        imageID_ = computeImageID();
        usable_ = true;
        JLOG(j_.info()) << "Hot patching enabled. ImageID " << imageID_;

        thread_ = std::thread([this] { run(); });
    }

    void
    stop() override
    {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        done_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

    uint256
    imageID() const override
    {
        return imageID_;
    }

    void
    accept(uint256 const& patchID, bool accepted) override
    {
        std::lock_guard lock(mutex_);
        if (accepted)
            accepted_.insert(patchID);
        else
            accepted_.erase(patchID);
        refused_.erase(patchID);
    }

    //--------------------------------------------------------------------------
    //
    // Applying
    //

    void
    onValidatedLedger(std::shared_ptr<ReadView const> const& ledger) override
    {
        if (!usable_ || !ledger->rules().enabled(featureHotPatch))
            return;

        // The patch for this image: armed is enough, its code is inert
        // until it activates.
        auto const sle = hotpatch::patchFor(*ledger, imageID_, true);
        if (!sle)
            return;

        auto const patchID = sle->getFieldH256(sfHotPatchID);
        auto const amendments = hotpatch::amendmentsOf(*sle);
        bool const active = sle->isFlag(lsfHotPatchActive);

        std::unique_lock lock(mutex_);

        if (applied_ == patchID || failed_.count(patchID) ||
            needRestart_.count(patchID))
            return;

        if (setup_.mode == Mode::accepted && !accepted_.count(patchID))
        {
            if (refused_.insert(patchID).second)
            {
                JLOG(j_.warn())
                    << "Hot patch " << patchID << " is "
                    << (active ? "active" : "armed")
                    << " for this server's image but has not been accepted "
                       "here. Accept it with 'hotpatch accept', or upgrade.";
            }
            return;
        }

        if (!pending_ || pending_->patchID != patchID)
        {
            auto const image = hotpatch::findImage(*sle, imageID_);
            auto blob = image ? hotpatch::readBlob(*ledger, *sle, *image)
                              : std::nullopt;
            if (!blob ||
                hotpatch::blobDigest(makeSlice(*blob)) !=
                    image->getFieldH256(sfDigest))
            {
                JLOG(j_.error()) << "Hot patch " << patchID
                                 << " cannot be read from the ledger.";
                return;
            }

            auto job = std::make_shared<Job>();
            job->patchID = patchID;
            job->decoded = decodeBlob(std::move(*blob), imageID_, j_);
            job->amendments = amendments;
            if (!job->decoded)
            {
                failed_.insert(patchID);
                return;
            }
            if (!active && sle->isFieldPresent(sfAmendment))
                job->deadline = sle->getFieldU32(sfLedgerSequence) +
                    hotpatch::armingLedgers;

            JLOG(j_.warn()) << "Hot patch " << patchID << " is "
                            << (active ? "active" : "armed")
                            << " for this server's image. Applying.";
            pending_ = job;
            wake_.notify_all();
        }

        // Has this ledger already enabled an amendment the patch brings?
        // Then the amendment table is about to find it unsupported and stop
        // the server, unless the patch gets applied first.
        bool late = false;
        if (active)
        {
            for (auto const& a : amendments)
                if (ledger->rules().enabled(a) &&
                    !app_.getAmendmentTable().isSupported(a))
                    late = true;
        }

        if (late)
        {
            JLOG(j_.warn()) << "Hot patch " << patchID
                            << " is already in force. Waiting for it to be "
                               "applied.";
            done_.wait_for(lock, lateWait, [&] {
                return stopping_ || applied_ == patchID ||
                    failed_.count(patchID) || needRestart_.count(patchID);
            });
            if (applied_ != patchID && !stopping_)
                giveUp(patchID, "it is in force and could not be applied");
            return;
        }

        if (pending_ && pending_->patchID == patchID && pending_->deadline &&
            ledger->seq() + deadlineMargin >= *pending_->deadline)
        {
            giveUp(patchID, "it is about to activate and is still not applied");
        }
    }

private:
    // Called with mutex_ held.
    void
    giveUp(uint256 const& patchID, char const* why)
    {
        static constexpr char const* countVar = "XAHAUD_HOTPATCH_RESTARTS";

        if (setup_.onFail == OnFail::wait || restartRequested_)
            return;

        // A patch that can never be applied here is not helped by starting
        // again, and neither is one that has already had three tries.
        int restarts = 0;
        if (auto const env = std::getenv(countVar))
            restarts = std::atoi(env);
        bool const restart = setup_.onFail == OnFail::restart &&
            !failed_.count(patchID) && restarts < 3;

        JLOG(j_.fatal()) << "Hot patch " << patchID << ": " << why << ". "
                         << (restart ? "Restarting to apply it at startup."
                                     : "Stopping.");

        if (restart)
        {
            ::setenv(countVar, std::to_string(restarts + 1).c_str(), 1);
            restartRequested_ = true;
            app_.signalStop("Restarting to apply a hot patch.");
        }
        else
        {
            app_.signalStop(
                "A hot patch for this server's image could not be applied. "
                "Upgrade xahaud.");
        }
    }

    void
    run()
    {
        beast::setCurrentThreadName("hotpatch");

        using namespace std::chrono_literals;
        std::unique_lock lock(mutex_);
        for (;;)
        {
            wake_.wait(lock, [&] { return stopping_ || pending_; });
            if (stopping_)
                return;

            auto const job = pending_;

            lock.unlock();
            hotpatch::core::Stats stats;
            auto const status = hotpatch::core::apply(
                &job->decoded->payload, setup_.stopTimeoutMs, &stats);
            lock.lock();

            ++job->attempts;
            job->last = status;
            lastStats_ = stats;

            using hotpatch::core::Status;
            if (status == Status::ok)
            {
                JLOG(j_.warn())
                    << "Hot patch " << job->patchID << " applied after "
                    << job->attempts << " attempt(s): " << stats.sitesWritten
                    << " sites written, " << stats.threads
                    << " threads stopped for " << stats.stoppedMicros << "us.";

                // The code for these is now part of this process.
                for (auto const& a : job->amendments)
                    app_.getAmendmentTable().markHotPatched(
                        a, "HotPatch:" + to_string(job->patchID));

                applied_ = job->patchID;
                if (pending_ == job)
                    pending_.reset();
                done_.notify_all();
                continue;
            }

            if (status == Status::busy || status == Status::timeout)
            {
                // Somebody is running the code being replaced, or could not
                // be stopped. Both pass.
                if (job->attempts == 1 || job->attempts % 64 == 0)
                {
                    JLOG(j_.info())
                        << "Hot patch " << job->patchID << " not applied yet ("
                        << to_string(status) << ", attempt " << job->attempts
                        << ", thread " << stats.busyThread << " at image+"
                        << std::hex << stats.busyOffset << std::dec << ").";
                }
                wake_.wait_for(lock, 250ms, [&] { return stopping_; });
                continue;
            }

            if (status == Status::arenaInUse)
            {
                // Fine in itself: this process has mapped something there
                // before. A fresh process has not.
                JLOG(j_.warn()) << "Hot patch " << job->patchID
                                << " needs a restart to be applied.";
                if (pending_ == job)
                    pending_.reset();
                needRestart_.insert(job->patchID);
                giveUp(job->patchID, "its payload overlaps one already mapped");
                done_.notify_all();
                continue;
            }

            JLOG(j_.error())
                << "Hot patch " << job->patchID
                << " cannot be applied to this server: " << to_string(status);
            failed_.insert(job->patchID);
            if (pending_ == job)
                pending_.reset();
            done_.notify_all();
        }
    }

    //--------------------------------------------------------------------------
    //
    // Voting
    //

    // A blob that is not on the ledger yet, from [hotpatch] blob_dir.
    std::optional<Blob>
    localBlob(STObject const& image) const
    {
        if (setup_.blobDir.empty())
            return std::nullopt;

        auto const digest = image.getFieldH256(sfDigest);
        std::ifstream f(
            setup_.blobDir + "/" + to_string(digest) + ".xhp",
            std::ios::binary);
        if (!f)
            return std::nullopt;

        Blob blob(
            (std::istreambuf_iterator<char>(f)),
            std::istreambuf_iterator<char>());
        if (blob.size() != image.getFieldU32(sfHotPatchSize) ||
            hotpatch::blobDigest(makeSlice(blob)) != digest)
            return std::nullopt;
        return blob;
    }

    // Whether this server could keep up with the network if `patch` went
    // into force. A patch that enables no amendment changes nothing every
    // server must agree on, so any server can live with it.
    bool
    canSupport(ReadView const& ledger, SLE const& patch) const
    {
        auto const amendments = hotpatch::amendmentsOf(patch);
        if (amendments.empty())
            return true;

        // a build that has the code compiled in
        auto const& table = app_.getAmendmentTable();
        if (std::all_of(amendments.begin(), amendments.end(), [&](auto& a) {
                return table.isSupported(a);
            }))
            return true;

        // a build that can be patched
        if (!usable_)
            return false;
        auto const image = hotpatch::findImage(patch, imageID_);
        if (!image)
            return false;

        auto blob = hotpatch::readBlob(ledger, patch, *image);
        if (!blob)
            blob = localBlob(*image);
        if (!blob)
            return false;

        auto const decoded = decodeBlob(std::move(*blob), imageID_, j_);
        if (!decoded)
            return false;

        using hotpatch::core::Status;
        auto const status = hotpatch::core::check(decoded->payload);
        return status == Status::ok || status == Status::busy ||
            status == Status::arenaInUse;
    }

public:
    void
    doValidation(ReadView const& ledger, STValidation& v) override
    {
        // Servers on older builds cannot parse these fields.
        if (!ledger.rules().enabled(featureHotPatch))
            return;

        if (usable_)
            v.setFieldH256(sfImageID, imageID_);

        std::set<uint256> accepted;
        {
            std::lock_guard lock(mutex_);
            accepted = accepted_;
        }

        std::vector<uint256> votes;
        for (auto const& id : accepted)
        {
            auto const sle = ledger.read(keylet::hotPatch(id));
            if (!sle || sle->isFlag(lsfHotPatchArmed) ||
                sle->isFlag(lsfHotPatchActive))
                continue;
            if (!canSupport(ledger, *sle))
            {
                JLOG(j_.warn()) << "Not voting for hot patch " << id
                                << ": this server could not run it.";
                continue;
            }
            votes.push_back(id);
            if (votes.size() == hotpatch::maxVotes)
                break;
        }

        if (!votes.empty())
            v.setFieldV256(sfHotPatches, STVector256(sfHotPatches, votes));
    }

    void
    doVoting(
        std::shared_ptr<ReadView const> const& lcl,
        std::vector<std::shared_ptr<STValidation>> const& validations,
        std::shared_ptr<SHAMap> const& initialPosition) override
    {
        if (!lcl->rules().enabled(featureHotPatch))
            return;

        // One vote per validator per patch.
        std::map<uint256, int> votes;
        for (auto const& val : validations)
        {
            if (!val->isFieldPresent(sfHotPatches))
                continue;
            std::set<uint256> seen;
            for (auto const& id : val->getFieldV256(sfHotPatches))
            {
                if (seen.size() == hotpatch::maxVotes)
                    break;
                if (seen.insert(id).second)
                    ++votes[id];
            }
        }

        // The bar an amendment has to clear.
        int const trusted = static_cast<int>(validations.size());
        int const threshold = std::max(
            1,
            static_cast<int>(
                (trusted * postFixAmendmentMajorityCalcThreshold.num) /
                postFixAmendmentMajorityCalcThreshold.den));
        auto passes = [&](uint256 const& id) {
            auto const it = votes.find(id);
            if (it == votes.end())
                return false;
            return trusted == 1 ? it->second >= threshold
                                : it->second > threshold;
        };

        auto const listed = hotpatch::listedPatches(*lcl);
        std::set<uint256> candidates(listed.begin(), listed.end());
        for (auto const& [id, count] : votes)
            candidates.insert(id);

        auto const now = lcl->parentCloseTime().time_since_epoch().count();
        auto const majorityTime = app_.config().AMENDMENT_MAJORITY_TIME.count();
        auto const seq = lcl->seq() + 1;
        std::size_t listedCount = listed.size();

        for (auto const& id : candidates)
        {
            auto const sle = lcl->read(keylet::hotPatch(id));
            if (!sle || sle->isFlag(lsfHotPatchActive))
                continue;

            std::uint32_t action = 0;
            if (sle->isFlag(lsfHotPatchArmed))
            {
                if (seq >= sle->getFieldU32(sfLedgerSequence) +
                        hotpatch::armingLedgers)
                    action = tfHotPatchActivate;
            }
            else if (!sle->isFieldPresent(sfCloseTime))
            {
                if (passes(id) && listedCount < hotpatch::maxListed)
                {
                    action = tfGotMajority;
                    ++listedCount;
                }
            }
            else if (!passes(id))
            {
                action = tfLostMajority;
            }
            else if (
                now >= sle->getFieldU32(sfCloseTime) &&
                now - sle->getFieldU32(sfCloseTime) >=
                    static_cast<std::uint64_t>(majorityTime) &&
                hotpatch::isComplete(*sle))
            {
                action = tfHotPatchArm;
            }

            if (!action)
                continue;

            STTx const tx(ttHOT_PATCH_ENABLE, [&](auto& obj) {
                obj.setAccountID(sfAccount, AccountID());
                obj.setFieldH256(sfHotPatchID, id);
                obj.setFieldU32(sfLedgerSequence, seq);
                obj.setFieldU32(sfFlags, action);
            });

            Serializer s;
            tx.add(s);

            JLOG(j_.warn())
                << "Hot patch " << id << ": adding pseudo-transaction "
                << tx.getTransactionID() << " (flags " << std::hex << action
                << std::dec << ", " << (votes.count(id) ? votes[id] : 0)
                << " of " << trusted << " votes)";

            initialPosition->addGiveItem(
                SHAMapNodeType::tnTRANSACTION_NM,
                make_shamapitem(tx.getTransactionID(), s.slice()));
        }
    }

    //--------------------------------------------------------------------------

    Json::Value
    getJson(ReadView const* validated) const override
    {
        Json::Value ret(Json::objectValue);

        ret["supported"] = hotpatch::core::supported();
        ret["mode"] = setup_.mode == Mode::off ? "off"
            : setup_.mode == Mode::accepted    ? "accepted"
                                               : "network";
        if (usable_)
        {
            ret["image_id"] = to_string(imageID_);
            ret["sites"] =
                static_cast<Json::UInt>(hotpatch::core::activeSites());
        }

        std::lock_guard lock(mutex_);

        if (applied_)
            ret["applied"] = to_string(*applied_);

        if (pending_)
        {
            auto& p = ret["pending"] = Json::objectValue;
            p["patch"] = to_string(pending_->patchID);
            p["attempts"] = pending_->attempts;
            p["status"] = to_string(pending_->last);
            if (pending_->deadline)
                p["deadline"] = *pending_->deadline;
        }

        auto& accepted = ret["accepted"] = Json::arrayValue;
        for (auto const& id : accepted_)
            accepted.append(to_string(id));

        auto& failed = ret["failed"] = Json::arrayValue;
        for (auto const& id : failed_)
            failed.append(to_string(id));

        if (!validated || !validated->rules().enabled(featureHotPatch))
            return ret;

        // What the ledger says: the listed patches, and any accepted here
        // that are still only proposals.
        auto ids = hotpatch::listedPatches(*validated);
        for (auto const& id : accepted_)
            if (std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);

        auto& patches = ret["patches"] = Json::arrayValue;
        for (auto const& id : ids)
        {
            auto const sle = validated->read(keylet::hotPatch(id));
            if (!sle)
                continue;

            Json::Value p(Json::objectValue);
            p["patch"] = to_string(id);
            p["state"] = sle->isFlag(lsfHotPatchActive) ? "active"
                : sle->isFlag(lsfHotPatchArmed)         ? "armed"
                : sle->isFieldPresent(sfCloseTime)      ? "majority"
                                                        : "proposed";
            if (sle->isFlag(lsfHotPatchArmed))
                p["activates_after"] = sle->getFieldU32(sfLedgerSequence) +
                    hotpatch::armingLedgers;
            p["complete"] = hotpatch::isComplete(*sle);
            p["for_this_image"] =
                usable_ && hotpatch::findImage(*sle, imageID_) != nullptr;

            auto& amendments = p["amendments"] = Json::arrayValue;
            for (auto const& a : hotpatch::amendmentsOf(*sle))
                amendments.append(to_string(a));

            patches.append(std::move(p));
        }

        return ret;
    }
};

}  // namespace

bool
HotPatchManager::restartRequested()
{
    return restartRequested_;
}

HotPatchManager::Setup
setup_HotPatchManager(Section const& hotpatch, Section const& accepted)
{
    HotPatchManager::Setup setup;

    std::string mode;
    if (get_if_exists(hotpatch, "mode", mode))
    {
        if (boost::iequals(mode, "off"))
            setup.mode = HotPatchManager::Mode::off;
        else if (boost::iequals(mode, "accepted"))
            setup.mode = HotPatchManager::Mode::accepted;
        else if (boost::iequals(mode, "network"))
            setup.mode = HotPatchManager::Mode::network;
        else
            Throw<std::runtime_error>(
                "Invalid mode '" + mode +
                "' in [hotpatch]: expected off, accepted or network");
    }

    std::string onFail;
    if (get_if_exists(hotpatch, "on_fail", onFail))
    {
        if (boost::iequals(onFail, "restart"))
            setup.onFail = HotPatchManager::OnFail::restart;
        else if (boost::iequals(onFail, "stop"))
            setup.onFail = HotPatchManager::OnFail::stop;
        else if (boost::iequals(onFail, "wait"))
            setup.onFail = HotPatchManager::OnFail::wait;
        else
            Throw<std::runtime_error>(
                "Invalid on_fail '" + onFail +
                "' in [hotpatch]: expected restart, stop or wait");
    }

    get_if_exists(hotpatch, "blob_dir", setup.blobDir);
    get_if_exists(hotpatch, "stop_timeout_ms", setup.stopTimeoutMs);

    for (auto const& line : accepted.lines())
    {
        // "<PatchID>" optionally followed by a comment
        auto const id = line.substr(0, line.find_first_of(" \t#"));
        if (id.empty())
            continue;
        uint256 patchID;
        if (!patchID.parseHex(id))
            Throw<std::runtime_error>(
                "Invalid PatchID '" + id + "' in [hotpatch_accept]");
        setup.accepted.insert(patchID);
    }

    return setup;
}

std::unique_ptr<HotPatchManager>
make_HotPatchManager(
    Application& app,
    HotPatchManager::Setup const& setup,
    beast::Journal journal)
{
    return std::make_unique<HotPatchManagerImpl>(app, setup, journal);
}

}  // namespace ripple
