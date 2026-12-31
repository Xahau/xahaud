//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2023 XRPL Labs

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

#include <test/jtx/genesis.h>
#include <test/jtx/hook.h>

#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {
namespace jtx {

namespace genesis {

Json::Value
mint(jtx::Account const& account, std::vector<genesis::GenMint> mints)
{
    using namespace jtx;
    Json::Value jv;
    jv[jss::TransactionType] = jss::GenesisMint;
    jv[jss::Account] = account.human();
    jv[jss::GenesisMints] = Json::arrayValue;

    uint32_t counter = 0;
    for (auto const& m : mints)
    {
        Json::Value inner = Json::objectValue;
        if (m.dest)
            inner[jss::Destination] = *m.dest;
        if (m.amt)
            inner[jss::Amount] = (*m.amt).value().getJson(JsonOptions::none);
        if (m.marks)
            inner[jss::GovernanceMarks] = *m.marks;
        if (m.flags)
            inner[jss::GovernanceFlags] = *m.flags;

        jv[jss::GenesisMints][counter] = Json::objectValue;
        jv[jss::GenesisMints][counter][jss::GenesisMint] = inner;
        counter++;
    }
    return jv;
}

Json::Value
setMintHook(jtx::Account const& account)
{
    return sethook(account, {{hso_create(genesis::MintTestHook)}});
}

Json::Value
setAcceptHook(jtx::Account const& account, std::vector<jtx::hookparam> params)
{
    return sethook(
        account,
        {{hso_create(
            genesis::AcceptHook,
            hookflags(hsfOVERRIDE | hsfCOLLECT),
            hookparams(params))}});
}

std::string
makeBlob(std::vector<std::tuple<
             std::optional<AccountID>,
             std::optional<STAmount>,
             std::optional<uint256>,
             std::optional<uint256>>> entries)
{
    std::string blob = "F060";

    for (auto const& [acc, amt, flags, marks] : entries)
    {
        STObject m(sfGenesisMint);
        if (acc)
            m.setAccountID(sfDestination, *acc);
        if (amt)
            m.setFieldAmount(sfAmount, *amt);
        if (flags)
            m.setFieldH256(sfGovernanceFlags, *flags);
        if (marks)
            m.setFieldH256(sfGovernanceMarks, *marks);

        Serializer s;
        m.add(s);
        blob += "E060" + strHex(s.getData()) + "E1";
    }

    blob += "F1";
    return blob;
}

}  // namespace genesis

}  // namespace jtx
}  // namespace test
}  // namespace ripple
