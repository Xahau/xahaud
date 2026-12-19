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

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/HotPatchManager.h>
#include <xrpld/rpc/Context.h>
#include <xrpl/protocol/ErrorCodes.h>
#include <xrpl/protocol/RPCErr.h>
#include <xrpl/protocol/jss.h>

namespace ripple {

// {
//   patch : <PatchID>      // optional
//   accept : true/false    // optional, requires patch
// }
//
// With no parameters, reports this server's hot patch status. With a patch
// and accept, accepts or rejects that patch: an accepted patch is voted for
// by a validator, and applied in mode "accepted".
Json::Value
doHotPatch(RPC::JsonContext& context)
{
    auto& manager = context.app.getHotPatchManager();
    auto const& params = context.params;

    if (params.isMember("accept"))
    {
        uint256 patchID;
        if (!params.isMember("patch") || !params["patch"].isString() ||
            !patchID.parseHex(params["patch"].asString()) ||
            !params["accept"].isBool())
            return rpcError(rpcINVALID_PARAMS);

        manager.accept(patchID, params["accept"].asBool());
    }
    else if (params.isMember("patch"))
    {
        return rpcError(rpcINVALID_PARAMS);
    }

    auto const validated = context.ledgerMaster.getValidatedLedger();
    return manager.getJson(validated.get());
}

}  // namespace ripple
