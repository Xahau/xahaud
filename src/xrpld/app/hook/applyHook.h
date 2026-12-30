#ifndef APPLY_HOOK_INCLUDED
#define APPLY_HOOK_INCLUDED 1
#include <xrpld/app/hook/HookAPI.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/tx/detail/ApplyContext.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/hook/Macro.h>
#include <xrpl/hook/Misc.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/digest.h>
#include <any>
#include <cassert>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <utility>
#include <vector>
#include <wasmedge/wasmedge.h>

namespace hook {
struct HookContext;
struct HookResult;
bool
isEmittedTxn(ripple::STTx const& tx);

// One account's entry in the HookStateMap.
struct HookStateMapEntry
{
    int64_t availableForReserves;  // remaining available ownercount
    int64_t namespaceCount;        // total namespace count
    uint16_t hookStateScale;       // hook state scale
    std::map<
        ripple::uint256,  // namespace
        std::map<
            ripple::uint256,  // key
            std::pair<
                bool,            // is modified from ledger value
                ripple::Blob>>>  // the value
        namespaces;
};

// This map type acts as both a read and write cache for hook execution
// and is preserved across the execution of the set of hook chains
// being executed in the current transaction. It is committed to lgr
// only upon tesSuccess for the otxn.
class HookStateMap : public std::map<
                         ripple::AccountID,  // account that owns the state
                         HookStateMapEntry>
{
public:
    uint32_t modified_entry_count = 0;  // track the number of total modified
};

using namespace ripple;
std::vector<std::pair<AccountID, bool>>
getTransactionalStakeHolders(STTx const& tx, ReadView const& rv);
}  // namespace hook

namespace hook_api {

// for debugging if you want a lot of output change to 1
#define HOOK_DBG 0
#define DBG_PRINTF \
    if (HOOK_DBG)  \
    printf
#define DBG_FPRINTF \
    if (HOOK_DBG)   \
    fprintf

#pragma push_macro("HOOK_API_DEFINITION")
#undef HOOK_API_DEFINITION

#define HOOK_WRAP_PARAMS(...) __VA_ARGS__
#define HOOK_API_DEFINITION(RETURN_TYPE, FUNCTION_NAME, PARAMS_TUPLE, ...) \
    DECLARE_HOOK_FUNCTION(                                                 \
        RETURN_TYPE, FUNCTION_NAME, HOOK_WRAP_PARAMS PARAMS_TUPLE);

#include <xrpl/hook/hook_api.macro>

#undef HOOK_API_DEFINITION
#undef HOOK_WRAP_PARAMS
#pragma pop_macro("HOOK_API_DEFINITION")

} /* end namespace hook_api */

namespace hook {

bool
canHook(
    STTx const& tx,
    ripple::uint256 hookOn,
    std::optional<ripple::Blob> hookName);

bool
canEmit(ripple::TxType txType, ripple::uint256 hookCanEmit);

ripple::uint256
getHookCanEmit(
    ripple::STObject const& hookObj,
    std::shared_ptr<SLE const> const& hookDef);

ripple::uint256
getHookOn(
    STObject const& obj,
    std::shared_ptr<SLE const> const& def,
    SField const& field);

struct HookResult;

// What a hook is being run for. Decides whether hook() or cbak() is called
// and the argument it receives.
enum class ExecutionMode {
    Strong,               // hook(0), before the otxn is applied
    Weak,                 // hook(1), after the otxn is applied
    AgainAsWeak,          // hook(2), requested with hook_again
    Callback,             // cbak(0), the emitted txn was applied
    CallbackEmitFailure,  // cbak(1), the emitted txn could not be applied
};

constexpr bool
isCallback(ExecutionMode mode)
{
    return mode == ExecutionMode::Callback ||
        mode == ExecutionMode::CallbackEmitFailure;
}

constexpr bool
isStrong(ExecutionMode mode)
{
    return mode == ExecutionMode::Strong;
}

// the argument hook() or cbak() is called with
constexpr uint32_t
wasmParam(ExecutionMode mode)
{
    // no default, so the compiler reports a mode that is missing here
    switch (mode)
    {
        case ExecutionMode::Strong:
        case ExecutionMode::Callback:
            return 0;
        case ExecutionMode::Weak:
        case ExecutionMode::CallbackEmitFailure:
            return 1;
        case ExecutionMode::AgainAsWeak:
            return 2;
    }

    // plain assert: the instrumentation macros are not for constexpr functions
    assert(false && "hook::wasmParam : invalid execution mode");
    return 0;
}

// Whose hook chain is being run, or charged for, and with what standing.
enum class ChainRole {
    Originator,  // the otxn account: HookOnOutgoing, can roll back
    StrongTSH,   // a stakeholder that can roll back: HookOnIncoming
    WeakTSH,     // a stakeholder that cannot: HookOnIncoming, and only its
                 // hooks with hsfCOLLECT
};

constexpr bool
isOutgoing(ChainRole role)
{
    return role == ChainRole::Originator;
}

constexpr bool
isStrong(ChainRole role)
{
    return role != ChainRole::WeakTSH;
}

// Whether the hook at this entry of an account's sfHooks fires for tx when
// the account's chain is run in this role: its HookOn for that direction and
// its HookName admit tx and, in a weak stakeholder's chain, it has hsfCOLLECT.
// calculateHookChainFee charges for the hooks this accepts and
// executeHookChain runs no others. It may run fewer: a hook can be skipped
// with hook_skip, and the chain stops at the first hook that does not accept.
bool
firesFor(
    STTx const& tx,
    ripple::STObject const& hookObj,
    std::shared_ptr<SLE const> const& hookDef,
    ChainRole role);

// Run one hook. What is installed is given as it is in the ledger: the
// definition, and the entry of the account's sfHooks that points at it. The
// hash, namespace, HookCanEmit, parameters, wasm and whether there is a cbak
// are read from the two.
// A weak or again-as-weak execution that does not end in accept, or that
// throws, leaves stateMap as it found it. A strong execution or a callback
// leaves its writes in the map however it ends: what becomes of them is up to
// the caller.
HookResult
apply(
    std::shared_ptr<SLE const> const& hookDef,
    ripple::STObject const& hookObj,
    std::map<
        ripple::uint256, /* hook hash */
        std::map<ripple::Blob, ripple::Blob>> hookParamOverrides,
    HookStateMap& stateMap,
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& account, /* the account the hook is INSTALLED ON
                                         not always the otxn account */
    ExecutionMode mode,
    uint8_t hookChainPosition,
    // result of apply() if this is weak exec
    std::shared_ptr<STObject const> const& provisionalMeta,
    // fix20261005: the original emitted transaction for a ttEMIT_FAILURE
    // callback, captured before the cleanup pseudo removed its
    // ltEMITTED_TXN entry. Ignored before the fix.
    std::optional<ripple::STObject> const& emitFailureTxn = std::nullopt);

struct HookContext;

int64_t
computeExecutionFee(uint64_t instructionCount);
int64_t
computeCreationFee(uint64_t byteCount);

struct HookResult
{
    // the txid of the sethook, used for caching (one day)
    ripple::uint256 const hookSetTxnID;
    ripple::uint256 const hookHash;
    ripple::uint256 const hookCanEmit;
    ripple::Keylet const accountKeylet;
    ripple::Keylet const hookKeylet;
    ripple::AccountID const account;
    ripple::AccountID const otxnAccount;
    ripple::uint256 const hookNamespace;

    std::queue<std::shared_ptr<ripple::Transaction>>
        emittedTxn{};  // etx stored here until accept/rollback
    HookStateMap& stateMap;
    uint16_t changedStateCount = 0;
    std::map<
        ripple::uint256,  // hook hash
        std::map<
            ripple::Blob,  // hook param name
            ripple::Blob   // hook param value
            >>
        hookParamOverrides;

    std::map<ripple::Blob, ripple::Blob> hookParams;
    std::set<ripple::uint256> hookSkips;
    hook_api::ExitType exitType = hook_api::ExitType::ROLLBACK;
    std::string exitReason{""};
    int64_t exitCode{-1};
    uint64_t instructionCount{0};
    bool hasCallback = false;  // true iff this hook wasm has a cbak function
    ExecutionMode mode = ExecutionMode::Weak;
    uint32_t overrideCount = 0;
    uint8_t hookChainPosition = 0;
    bool foreignStateSetDisabled = false;
    bool executeAgainAsWeak =
        false;  // hook_again allows strong pre-apply to nominate
                // additional weak post-apply execution
    std::shared_ptr<STObject const> provisionalMeta;
    std::set<std::pair<AccountID, uint256 /* namespace */>>
        foreignStateGrantCache;  // add found grants here to avoid rechecking
};

class HookExecutor;

struct SlotEntry
{
    std::shared_ptr<const ripple::STObject> storage;
    const ripple::STBase* entry;  // raw pointer into the storage, that can be
                                  // freely pointed around inside
};

struct HookContext
{
    ripple::ApplyContext& applyCtx;
    // log sink for this execution; resolved once instead of per host call
    // (Logs::get takes a global mutex). Sinks are never removed from Logs,
    // and thresholds live in the sink, so this stays valid and current.
    beast::Journal j{applyCtx.app.journal("View")};
    // slots are used up by requesting objects from inside the hook
    // the map stores pairs consisting of a memory view and whatever shared or
    // unique ptr is required to keep the underlying object alive for the
    // duration of the hook's execution slot number -> { keylet or hash, {
    // pointer to current object, storage for that object } }
    std::map<uint32_t, SlotEntry> slot{};
    std::queue<uint32_t> slot_free{};
    uint32_t slot_counter{0};  // uint16 to avoid accidental overflow and to
                               // allow more slots in future
    uint16_t emit_nonce_counter{
        0};  // incremented whenever nonce is called to ensure unique nonces
    uint16_t ledger_nonce_counter{0};
    uint16_t rng_draws{0};  // featureRNG: dice/random calls this execution
    int64_t expected_etxn_count{-1};  // make this a 64bit int so the uint32
                                      // from the hookapi cant overflow it
    std::map<ripple::uint256, bool> nonce_used{};
    uint32_t generation =
        0;  // used for caching, only generated when txn_generation is called
    uint64_t burden =
        0;  // used for caching, only generated when txn_burden is called
    std::map<uint32_t, uint32_t>
        guard_map{};  // iteration guard map <id -> upto_iteration>
    // calls to _g, over all ids, in this execution
    uint32_t guard_calls{0};
    HookResult result;
    std::optional<ripple::STObject>
        emitFailure;  // if this is a callback from a failed
                      // emitted txn then this optional becomes
                      // populated with the SLE
    const HookExecutor* module = 0;

    // Lazy-initialized HookAPI member
    mutable std::unique_ptr<HookAPI> api_;

    // Access the HookAPI instance (lazy initialization)
    HookAPI&
    api() const
    {
        if (!api_)
            api_ = std::make_unique<HookAPI>(const_cast<HookContext&>(*this));
        return *api_;
    }
};

bool
addHookNamespaceEntry(ripple::SLE& sleAccount, ripple::uint256 ns);

bool
removeHookNamespaceEntry(ripple::SLE& sleAccount, ripple::uint256 ns);

ripple::TER
setHookState(
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& acc,
    ripple::uint256 const& ns,
    ripple::uint256 const& key,
    ripple::Slice const& data);

// write hook execution metadata and remove emitted transaction ledger entries
ripple::TER
finalizeHookResult(
    hook::HookResult& hookResult,
    ripple::ApplyContext&,
    bool doEmit);

// write state map to ledger
// every account whose hook state was successfully written is inserted into
// `written` (own and foreign namespaces alike); deleting an entry that does
// not exist is not a write
ripple::TER
finalizeHookState(
    HookStateMap const&,
    ripple::ApplyContext&,
    std::set<ripple::AccountID>& written);

// if the txn being executed was an emitted txn then this removes it from the
// emission directory
ripple::TER
removeEmissionEntry(ripple::ApplyContext& applyCtx);

// the hook's parameters: the definition's defaults overlaid with the ones
// set on the hook object
std::map<ripple::Blob, ripple::Blob>
gatherHookParameters(
    std::shared_ptr<ripple::STLedgerEntry const> const& hookDef,
    ripple::STObject const& hookObj);

// RH TODO: call destruct for these on rippled shutdown
#define ADD_HOOK_FUNCTION(F, ctx)                          \
    {                                                      \
        WasmEdge_FunctionInstanceContext* hf =             \
            WasmEdge_FunctionInstanceCreate(               \
                hook_api::WasmFunctionType##F,             \
                hook_api::WasmFunction##F,                 \
                (void*)(&ctx),                             \
                0);                                        \
        WasmEdge_ModuleInstanceAddFunction(                \
            importObj, hook_api::WasmFunctionName##F, hf); \
    }

#define HR_ACC() hookResult.account << "-" << hookResult.otxnAccount
#define HC_ACC() hookCtx.result.account << "-" << hookCtx.result.otxnAccount

// create these once at boot and keep them
static WasmEdge_String exportName = WasmEdge_StringCreateByCString("env");
static WasmEdge_String tableName = WasmEdge_StringCreateByCString("table");
static auto* tableType = WasmEdge_TableTypeCreate(
    WasmEdge_RefType_FuncRef,
    {.HasMax = true, .Shared = false, .Min = 10, .Max = 20});
static auto* memType = WasmEdge_MemoryTypeCreate(
    {.HasMax = true, .Shared = false, .Min = 1, .Max = 1});
static WasmEdge_String memName = WasmEdge_StringCreateByCString("memory");
static WasmEdge_String cbakFunctionName =
    WasmEdge_StringCreateByCString("cbak");
static WasmEdge_String hookFunctionName =
    WasmEdge_StringCreateByCString("hook");

// see: lib/system/allocator.cpp
#define WasmEdge_kPageSize 65536ULL

/**
 * HookExecutor is effectively a two-part function:
 * The first part sets up the Hook Api inside the wasm import, ready for use
 * (this is done during object construction.)
 * The second part is actually executing webassembly instructions
 * this is done during execteWasm function.
 * The instance is single use.
 */
class HookExecutor
{
private:
    bool spent = false;  // a HookExecutor can only be used once

public:
    HookContext& hookCtx;
    WasmEdge_ModuleInstanceContext* importObj;

    class WasmEdgeVM
    {
    public:
        WasmEdge_ConfigureContext* conf = NULL;
        WasmEdge_VMContext* ctx = NULL;

        WasmEdgeVM()
        {
            conf = WasmEdge_ConfigureCreate();
            if (!conf)
                return;
            WasmEdge_ConfigureStatisticsSetInstructionCounting(conf, true);
            ctx = WasmEdge_VMCreate(conf, NULL);
        }

        bool
        sane()
        {
            return ctx && conf;
        }

        ~WasmEdgeVM()
        {
            if (conf)
                WasmEdge_ConfigureDelete(conf);
            if (ctx)
                WasmEdge_VMDelete(ctx);
        }
    };

    // if an error occured return a string prefixed with `prefix` followed by
    // the error description
    static std::optional<std::string>
    getWasmError(std::string prefix, WasmEdge_Result& res)
    {
        if (WasmEdge_ResultOK(res))
            return {};

        const char* msg = WasmEdge_ResultGetMessage(res);
        return prefix + ": " + (msg ? msg : "unknown error");
    }

    /**
     * Validate that a web assembly blob can be loaded by wasmedge
     */
    static std::optional<std::string>
    validateWasm(ripple::Slice wasm)
    {
        WasmEdgeVM vm;

        if (!vm.sane())
            return "Could not create WASMEDGE instance";

        WasmEdge_Result res =
            WasmEdge_VMLoadWasmFromBuffer(vm.ctx, wasm.data(), wasm.size());

        if (auto err = getWasmError("VMLoadWasmFromBuffer failed", res); err)
            return *err;

        res = WasmEdge_VMValidate(vm.ctx);

        if (auto err = getWasmError("VMValidate failed", res); err)
            return *err;

        return {};
    }

    /**
     * Execute web assembly byte code against the constructed Hook Context
     * Once execution has occured the exector is spent and cannot be used again
     * and should be destructed Information about the execution is populated
     * into hookCtx
     */
    void
    executeWasm(ripple::Slice wasm)
    {
        auto const& j = hookCtx.j;
        auto const mode = hookCtx.result.mode;

        // HookExecutor can only execute once
        XRPL_ASSERT(
            !spent,
            "HookExecutor::executeWasm : HookExecutor can only execute once");

        spent = true;

        JLOG(j.trace()) << "HookInfo[" << HC_ACC()
                        << "]: creating wasm instance";

        WasmEdge_LogOff();

        WasmEdgeVM vm;

        if (!vm.sane())
        {
            JLOG(j.warn()) << "HookError[" << HC_ACC()
                           << "]: Could not create WASMEDGE instance.";

            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            return;
        }

        WasmEdge_Result res =
            WasmEdge_VMRegisterModuleFromImport(vm.ctx, this->importObj);

        if (auto err = getWasmError("Import phase failed", res); err)
        {
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            JLOG(j.trace()) << "HookError[" << HC_ACC() << "]: " << *err;
            return;
        }

        WasmEdge_Value params[1] = {
            WasmEdge_ValueGenI32((int64_t)wasmParam(mode))};
        WasmEdge_Value returns[1];

        res = WasmEdge_VMRunWasmFromBuffer(
            vm.ctx,
            wasm.data(),
            wasm.size(),
            isCallback(mode) ? cbakFunctionName : hookFunctionName,
            params,
            1,
            returns,
            1);

        if (auto err = getWasmError("WASM VM error", res); err)
        {
            JLOG(j.warn()) << "HookError[" << HC_ACC() << "]: " << *err;
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            return;
        }

        auto* statsCtx = WasmEdge_VMGetStatisticsContext(vm.ctx);
        hookCtx.result.instructionCount =
            WasmEdge_StatisticsGetInstrCount(statsCtx);

        // RH NOTE: stack unwind will clean up WasmEdgeVM
    }

    HookExecutor(HookContext& ctx)
        : hookCtx(ctx), importObj(WasmEdge_ModuleInstanceCreate(exportName))
    {
        ctx.module = this;

        WasmEdge_LogSetDebugLevel();

#pragma push_macro("HOOK_API_DEFINITION")
#undef HOOK_API_DEFINITION

#define HOOK_WRAP_PARAMS(...) __VA_ARGS__
#define HOOK_API_DEFINITION(RETURN_TYPE, FUNCTION_NAME, PARAMS_TUPLE, ...) \
    ADD_HOOK_FUNCTION(FUNCTION_NAME, ctx);

#include <xrpl/hook/hook_api.macro>

#undef HOOK_API_DEFINITION
#undef HOOK_WRAP_PARAMS
#pragma pop_macro("HOOK_API_DEFINITION")

        WasmEdge_TableInstanceContext* hostTable =
            WasmEdge_TableInstanceCreate(tableType);
        WasmEdge_ModuleInstanceAddTable(importObj, tableName, hostTable);
        WasmEdge_MemoryInstanceContext* hostMem =
            WasmEdge_MemoryInstanceCreate(memType);
        WasmEdge_ModuleInstanceAddMemory(importObj, memName, hostMem);
    }

    ~HookExecutor()
    {
        WasmEdge_ModuleInstanceDelete(importObj);
    };
};

}  // namespace hook

#endif
