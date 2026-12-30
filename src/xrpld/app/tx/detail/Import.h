//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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

#ifndef RIPPLE_TX_IMPORT_H_INCLUDED
#define RIPPLE_TX_IMPORT_H_INCLUDED

#include <xrpld/app/tx/detail/Transactor.h>
#include <xrpld/core/Config.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Indexes.h>
#include <memory>

namespace ripple {

class Import : public Transactor
{
public:
    // featureExport: the most ledger headers an XPOP may carry after the
    // transaction's own (ledger.descendants), to end in one a quorum of its
    // network validated directly. Past twice what an export may wait
    // (Export::expiry and its grace), so anything still worth proving fits.
    static constexpr std::uint32_t maxDescendants = 1024;

    // newly imported accounts get 2 XRP
    template <typename V>
    static XRPAmount
    computeStartingBonus(V const& v)
    {
        auto const& fees = v.read(keylet::fees());

        uint64_t b = 1'000'000;
        uint64_t i = 200'000;

        // new fee object format
        if (fees && fees->isFieldPresent(sfReserveBaseDrops) &&
            fees->isFieldPresent(sfReserveIncrementDrops))
        {
            auto const base = fees->getFieldAmount(sfReserveBaseDrops);
            auto const incr = fees->getFieldAmount(sfReserveIncrementDrops);

            if (isXRP(base) && isXRP(incr))
            {
                b = base.xrp().drops();
                i = incr.xrp().drops();
            }
        }

        // old object format
        if (fees && fees->isFieldPresent(sfReserveBase) &&
            fees->isFieldPresent(sfReserveIncrement))
        {
            b = fees->getFieldU32(sfReserveBase);
            i = fees->getFieldU32(sfReserveIncrement);
        }

        uint64_t x = b + i * 5U;
        if (x > i && x > b)
            return XRPAmount{static_cast<ripple::XRPAmount::value_type>(x)};

        // fallback in case of overflow
        return XRPAmount{2 * DROPS_PER_XRP};
    }

    static constexpr ConsequencesFactoryType ConsequencesFactory{Custom};

    // The parsed and syntax checked sfBlob of an Import, or null if it has
    // none or it fails the check.
    static std::shared_ptr<Json::Value const>
    getXPOP(STTx const& tx, beast::Journal const& j);

    static std::
        pair<std::unique_ptr<STTx const>, std::unique_ptr<STObject const>>
        getInnerTxn(
            STTx const& outer,
            beast::Journal const& j,
            Json::Value const* xpop = 0);

    explicit Import(ApplyContext& ctx) : Transactor(ctx)
    {
    }

    static XRPAmount
    calculateBaseFee(ReadView const& view, STTx const& tx);

    /** The network whose validator lists the publisher key `pkHex` (as an
        XPOP's unl.public_key gives it) is trusted for, or nullopt if it is
        not trusted at all. (featureExport: an account's standing on each
        network it exports to is kept apart, so what comes back must name
        its network, and the list that proves it is what names it.)

        With featureExport the ledger decides: UNLReport.ImportVLKeys names
        the network (absent: the XRPL, 0). A key only [import_vl_keys] lists
        is trusted for the XRPL if the config gives it network 0 (matched by
        key, not spelling); for another network it is not trusted until
        validators have voted it into the ledger. So nodes that accept an
        Import agree on its network, but whether one under a config-only
        XRPL key is accepted at all still depends on each node's config.
        Before the amendment: a config key (exact string) is the XRPL, and a
        key the config gives another network is not vouched for by it. */
    static std::optional<std::uint32_t>
    vlNetwork(
        Config const& config,
        ReadView const& view,
        std::string const& pkHex);

    /** The network `pk` is recorded for in UNLReport.ImportVLKeys (absent:
        the XRPL, 0); nullopt if the ledger does not list it. The config is
        not consulted. */
    static std::optional<std::uint32_t>
    vlNetwork(ReadView const& view, PublicKey const& pk);

    /** The network an export goes to when its hook names none (and
        export_setup when asked for none): the one network the import VL
        keys in UNLReport.ImportVLKeys name, if they name exactly one (two
        keys for one network count once); otherwise 0, the XRPL. So where
        only one other network is known at all, a testnet (1) say, nothing
        has to name it. The ledger only: the value reaches Hook-visible
        bytes, so the node-local config must not enter. */
    static std::uint32_t
    soleNetwork(ReadView const& view);

    static TxConsequences
    makeTxConsequences(PreflightContext const& ctx);

    static bool
    checkExtraFeatures(PreflightContext const& ctx);

    static std::uint32_t
    getFlagsMask(PreflightContext const& ctx);

    static NotTEC
    preflight(PreflightContext const& ctx);

    static TER
    preclaim(PreclaimContext const& ctx);

    TER
    doApply() override;

private:
    void
    doRegularKey(std::shared_ptr<SLE>& sle, STTx const& stpTrans);

    void
    doSignerList(std::shared_ptr<SLE>& sle, STTx const& stpTrans);
};

}  // namespace ripple

#endif
