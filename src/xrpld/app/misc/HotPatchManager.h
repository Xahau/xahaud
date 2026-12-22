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

#ifndef RIPPLE_APP_MISC_HOTPATCHMANAGER_H_INCLUDED
#define RIPPLE_APP_MISC_HOTPATCHMANAGER_H_INCLUDED

#include <xrpld/ledger/ReadView.h>
#include <xrpl/basics/BasicConfig.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/STValidation.h>

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ripple {

class Application;
class SHAMap;

/** Everything this server does about hot patches (featureHotPatch).

    Three jobs, of which only the first two depend on how the server was
    built and configured:

      - Applying. When a patch that carries a blob for this server's image
        is armed, its code is applied to the running process, from a thread
        of the manager's own, well before the patch activates.

      - Voting. A validator votes for the patches its operator has accepted,
        provided it could run them.

      - Tallying. Every validator turns the votes it sees into the
        EnableHotPatch pseudo-transactions that move a patch from proposed
        to active. This is consensus machinery: it is the same in every
        build and ignores the [hotpatch] configuration.
*/
class HotPatchManager
{
public:
    enum class Mode {
        /** Never apply a patch. A patch that enables an amendment then
            amendment-blocks this server, like any amendment it lacks. */
        off,
        /** Apply only patches listed in [hotpatch_accept], or accepted
            with the hotpatch command. */
        accepted,
        /** Apply whatever the network arms. */
        network,
    };

    enum class OnFail {
        /** Restart the server. A starting server applies the patch before
            it does anything else. */
        restart,
        /** Stop the server. */
        stop,
        /** Keep trying. */
        wait,
    };

    struct Setup
    {
        Mode mode = Mode::off;
        OnFail onFail = OnFail::restart;
        /** PatchIDs the operator has accepted. They are voted for, and in
            Mode::accepted they are the only ones applied. */
        std::set<uint256> accepted;
        /** Where to look for a blob that is not on the ledger yet, as
            <digest>.xhp. Only used to decide whether to vote. */
        std::string blobDir;
        /** How long one attempt may hold the other threads stopped. */
        std::uint32_t stopTimeoutMs = 500;
    };

    virtual ~HotPatchManager() = default;

    /** Work out this server's ImageID and start the worker. */
    virtual void
    start() = 0;

    virtual void
    stop() = 0;

    /** This server's ImageID, or zero if it cannot be hot patched. */
    virtual uint256
    imageID() const = 0;

    /** Called for every fully validated ledger, before the amendment table
        sees it.

        Usually returns at once. If the ledger has already enabled an
        amendment whose code is in a patch this server has yet to apply, it
        waits for the patch to be applied.
    */
    virtual void
    onValidatedLedger(std::shared_ptr<ReadView const> const& ledger) = 0;

    /** Add this server's ImageID and votes to a validation of a voting
        ledger. */
    virtual void
    doValidation(ReadView const& ledger, STValidation& v) = 0;

    /** Add EnableHotPatch pseudo-transactions to the initial position of
        the ledger after a flag ledger. */
    virtual void
    doVoting(
        std::shared_ptr<ReadView const> const& lastClosedLedger,
        std::vector<std::shared_ptr<STValidation>> const& parentValidations,
        std::shared_ptr<SHAMap> const& initialPosition) = 0;

    /** Accept or reject a patch. Not remembered across restarts: list the
        PatchID in [hotpatch_accept] for that. */
    virtual void
    accept(uint256 const& patchID, bool accepted) = 0;

    /** Status for the hotpatch command. */
    virtual Json::Value
    getJson(ReadView const* validated) const = 0;

    /** Whether the server is stopping in order to be started again. */
    static bool
    restartRequested();
};

HotPatchManager::Setup
setup_HotPatchManager(Section const& hotpatch, Section const& accepted);

std::unique_ptr<HotPatchManager>
make_HotPatchManager(
    Application& app,
    HotPatchManager::Setup const& setup,
    beast::Journal journal);

}  // namespace ripple

#endif
