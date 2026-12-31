#ifndef APPLY_HOOK_INCLUDED
#define APPLY_HOOK_INCLUDED 1
#include <xrpld/app/hook/HookAPI.h>
#include <xrpld/app/misc/Transaction.h>
#include <xrpld/app/tx/detail/ApplyContext.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/hook/Macro.h>
#include <xrpl/hook/Misc.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/digest.h>
#include <algorithm>
#include <any>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wasmedge/wasmedge.h>

namespace hook {
struct HookContext;
struct HookResult;
bool
isEmittedTxn(ripple::STTx const& tx);

// This map type acts as both a read and write cache for hook execution
// and is preserved across the execution of the set of hook chains
// being executed in the current transaction. It is committed to lgr
// only upon tesSuccess for the otxn.
class HookStateMap : public std::map<
                         ripple::AccountID,  // account that owns the state
                         std::tuple<
                             int64_t,   // remaining available ownercount
                             int64_t,   // total namespace count
                             uint16_t,  // hook state scale
                             std::map<
                                 ripple::uint256,  // namespace
                                 std::map<
                                     ripple::uint256,  // key
                                     std::pair<
                                         bool,  // is modified from ledger value
                                         ripple::Blob>>>>>  // the value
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

HookResult
apply(
    ripple::uint256 const& hookSetTxnID, /* this is the txid of the sethook,
                                            used for caching (one day) */
    ripple::uint256 const&
        hookHash, /* hash of the actual hook byte code, used for metadata */
    ripple::uint256 const& hookCanEmit,
    ripple::uint256 const& hookNamespace,
    ripple::Blob const& wasm,
    std::map<
        std::vector<uint8_t>, /* param name  */
        std::vector<uint8_t>  /* param value */
        > const& hookParams,
    std::map<
        ripple::uint256, /* hook hash */
        std::map<std::vector<uint8_t>, std::vector<uint8_t>>> const&
        hookParamOverrides,
    HookStateMap& stateMap,
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& account, /* the account the hook is INSTALLED ON
                                         not always the otxn account */
    bool hasCallback,
    bool isCallback,
    bool isStrongTSH,
    uint32_t wasmParam,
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
    ripple::uint256 const hookSetTxnID;
    ripple::uint256 const hookHash;
    ripple::uint256 const hookCanEmit;
    ripple::Keylet const accountKeylet;
    ripple::Keylet const hookKeylet;
    ripple::AccountID const account;
    ripple::AccountID const otxnAccount;
    ripple::uint256 const hookNamespace;

    std::queue<
        std::shared_ptr<ripple::Transaction>,
        std::list<std::shared_ptr<ripple::Transaction>>>
        emittedTxn{};  // etx stored here until accept/rollback
    HookStateMap& stateMap;
    uint16_t changedStateCount = 0;
    std::map<
        ripple::uint256,  // hook hash
        std::map<
            std::vector<uint8_t>,  // hook param name
            std::vector<uint8_t>   // hook param value
            >>
        hookParamOverrides;

    std::map<std::vector<uint8_t>, std::vector<uint8_t>> const& hookParams;
    std::set<ripple::uint256> hookSkips;
    hook_api::ExitType exitType = hook_api::ExitType::ROLLBACK;
    std::string exitReason{""};
    int64_t exitCode{-1};
    uint64_t instructionCount{0};
    bool hasCallback = false;  // true iff this hook wasm has a cbak function
    bool isCallback =
        false;  // true iff this hook execution is a callback in action
    bool isStrong = false;
    uint32_t wasmParam = 0;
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

struct FlatGuardMap
{
    std::vector<std::pair<uint32_t, uint32_t>> entries;

    uint32_t&
    operator[](uint32_t id)
    {
        for (auto& kv : entries)
        {
            if (kv.first == id)
                return kv.second;
        }
        auto it = std::lower_bound(
            entries.begin(),
            entries.end(),
            id,
            [](auto const& kv, uint32_t key) { return kv.first < key; });
        return entries.emplace(it, id, 0u)->second;
    }

    void
    clear() noexcept
    {
        entries.clear();
    }

    bool
    operator==(FlatGuardMap const& other) const noexcept
    {
        return entries == other.entries;
    }
};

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
    std::queue<uint32_t, std::list<uint32_t>> slot_free{};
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
    FlatGuardMap guard_map{};  // iteration guard map <id -> upto_iteration>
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

// as above, writing to `view` instead of the view of an ApplyContext
ripple::TER
setHookState(
    ripple::ApplyView& view,
    beast::Journal const& j,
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
// if `written` is supplied, every account whose hook state was successfully
// written is inserted into it (own and foreign namespaces alike); deleting an
// entry that does not exist is not a write
ripple::TER
finalizeHookState(
    HookStateMap const&,
    ripple::ApplyContext&,
    ripple::uint256 const&,
    std::set<ripple::AccountID>* written = nullptr);

// As above, writing to `view` instead of the view of the ApplyContext. It
// stops at the first entry the ledger refuses and leaves the entries before
// it written, so a caller that cannot afford half a state map passes a
// Sandbox here and applies it only if this returns tesSUCCESS.
ripple::TER
finalizeHookState(
    HookStateMap const&,
    ripple::ApplyContext&,
    ripple::ApplyView& view,
    ripple::uint256 const&,
    std::set<ripple::AccountID>* written = nullptr);

// if the txn being executed was an emitted txn then this removes it from the
// emission directory
ripple::TER
removeEmissionEntry(ripple::ApplyContext& applyCtx);

bool /* retval of true means an error */
gatherHookParameters(
    std::shared_ptr<ripple::STLedgerEntry const> const& hookDef,
    ripple::STObject const& hookObj,
    std::map<std::vector<uint8_t>, std::vector<uint8_t>>& parameters,
    beast::Journal const& j_);

// RH TODO: call destruct for these on rippled shutdown
#define ADD_HOOK_FUNCTION(F, ctx)                    \
    {                                                \
        WasmEdge_FunctionInstanceContext* hf =       \
            WasmEdge_FunctionInstanceCreate(         \
                hook_api::WasmFunctionType##F,       \
                hook_api::WasmFunction##F,           \
                (void*)(&ctx),                       \
                0);                                  \
        WasmEdge_ModuleInstanceAddFunction(          \
            obj, hook_api::WasmFunctionName##F, hf); \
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

// Per-thread WasmEdge reuse. Nothing in this pool is shared across threads,
// so Block-STM workers cannot observe each other's VM state.
inline HookHostBinding&
hookHostBinding()
{
    thread_local HookHostBinding binding;
    return binding;
}

inline bool
wasmReuseEnabled()
{
    static int on = []() {
        char const* p = std::getenv("XAHAUD_WASM_REUSE");
        if (p && p[0] == '0' && p[1] == '\0')
            return 0;
        return 1;
    }();
    return on == 1;
}

inline bool
wasmVerifyEnabled()
{
    static int on = []() {
        char const* p = std::getenv("XAHAUD_WASM_VERIFY");
        return (p && p[0] == '1') ? 1 : 0;
    }();
    return on == 1;
}

// Content-addressed per-thread cache of parsed HookDefinition SLE fields.
// Keyed by (hookHash, hookSetTxnID) so even if a HookDefinition is deleted
// (refcount -> 0) and recreated with the same WASM bytes and different
// defaults, the new HookSetTxnID misses and never serves stale fields.
struct CachedHookDef
{
    ripple::uint256 hookSetTxnID;
    ripple::Blob wasm;
    std::optional<ripple::uint256> hookOn;
    std::optional<ripple::uint256> hookOnOutgoing;
    std::optional<ripple::uint256> hookOnIncoming;
    ripple::uint256 hookCanEmit;
    uint32_t flags = 0;
    ripple::uint256 hookNamespace;
    bool hasCallback = false;
    bool hasParametersField = false;
    std::map<std::vector<uint8_t>, std::vector<uint8_t>> defaultParams;
};

struct HookDefCache
{
    static constexpr std::size_t maxEntries = 256;
    struct Key
    {
        ripple::uint256 hookHash;
        ripple::uint256 hookSetTxnID;
        bool
        operator==(Key const& o) const noexcept
        {
            return hookHash == o.hookHash && hookSetTxnID == o.hookSetTxnID;
        }
    };
    struct KeyHash
    {
        std::size_t
        operator()(Key const& k) const noexcept
        {
            return std::hash<ripple::uint256>{}(k.hookHash) ^
                (std::hash<ripple::uint256>{}(k.hookSetTxnID) *
                 0x9e3779b97f4a7c15ULL);
        }
    };
    struct Entry
    {
        CachedHookDef def;
        std::list<Key>::iterator lru;
    };

    std::list<Key> lruOrder;
    std::unordered_map<Key, Entry, KeyHash> entries;

    CachedHookDef const&
    get(ripple::uint256 const& hookHash,
        std::shared_ptr<ripple::STLedgerEntry const> const& hookDef)
    {
        Key const key{hookHash, hookDef->getFieldH256(sfHookSetTxnID)};
        if (auto it = entries.find(key); it != entries.end())
        {
            if (it->second.lru != lruOrder.begin())
                lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lru);
            return it->second.def;
        }

        CachedHookDef d;
        d.hookSetTxnID = key.hookSetTxnID;
        d.wasm = hookDef->getFieldVL(sfCreateCode);
        if (hookDef->isFieldPresent(sfHookOn))
            d.hookOn = hookDef->getFieldH256(sfHookOn);
        if (hookDef->isFieldPresent(sfHookOnOutgoing))
            d.hookOnOutgoing = hookDef->getFieldH256(sfHookOnOutgoing);
        if (hookDef->isFieldPresent(sfHookOnIncoming))
            d.hookOnIncoming = hookDef->getFieldH256(sfHookOnIncoming);
        d.hookCanEmit = hookDef->isFieldPresent(sfHookCanEmit)
            ? hookDef->getFieldH256(sfHookCanEmit)
            : UINT256_BIT[ttHOOK_SET];
        d.flags = hookDef->getFieldU32(sfFlags);
        d.hookNamespace = hookDef->getFieldH256(sfHookNamespace);
        d.hasCallback = hookDef->isFieldPresent(sfHookCallbackFee);
        d.hasParametersField = hookDef->isFieldPresent(sfHookParameters);
        if (d.hasParametersField)
        {
            for (auto const& p : hookDef->getFieldArray(sfHookParameters))
            {
                d.defaultParams[p.getFieldVL(sfHookParameterName)] =
                    p.getFieldVL(sfHookParameterValue);
            }
        }

        lruOrder.push_front(key);
        auto [it, _] =
            entries.emplace(key, Entry{std::move(d), lruOrder.begin()});
        while (entries.size() > maxEntries && !lruOrder.empty())
        {
            entries.erase(lruOrder.back());
            lruOrder.pop_back();
        }
        return it->second.def;
    }

    static ripple::uint256
    resolveHookOn(
        ripple::STObject const& hookObj,
        CachedHookDef const& def,
        bool isOutgoing) noexcept
    {
        auto const& dirField = isOutgoing ? sfHookOnOutgoing : sfHookOnIncoming;
        if (hookObj.isFieldPresent(dirField))
            return hookObj.getFieldH256(dirField);
        if (hookObj.isFieldPresent(sfHookOn))
            return hookObj.getFieldH256(sfHookOn);
        auto const& defDir =
            isOutgoing ? def.hookOnOutgoing : def.hookOnIncoming;
        if (defDir)
            return *defDir;
        if (def.hookOn)
            return *def.hookOn;
        return ripple::uint256{0};
    }
};

inline HookDefCache&
hookDefCache()
{
    thread_local HookDefCache cache;
    return cache;
}

struct WasmThreadPool
{
    WasmEdge_ConfigureContext* conf = nullptr;
    WasmEdge_StatisticsContext* stats = nullptr;
    WasmEdge_ExecutorContext* exec = nullptr;
    WasmEdge_StoreContext* store = nullptr;
    WasmEdge_LoaderContext* loader = nullptr;
    WasmEdge_ValidatorContext* validator = nullptr;
    WasmEdge_ModuleInstanceContext* importObj = nullptr;
    bool importRegistered = false;

    // S1: the per-thread AST cache is bounded. Least recently used entries
    // are evicted once the cap is reached; eviction only costs a re-parse
    // and never changes what a hook does.
    static constexpr std::size_t maxCachedModules = 256;
    struct CachedModule
    {
        WasmEdge_ASTModuleContext* ast = nullptr;
        // S2: digest of the bytes this AST was parsed from.
        ripple::uint256 bytesDigest;
        bool importsHostMemOrTable = true;
        std::list<ripple::uint256>::iterator lru;
    };
    // Front is the most recently used hash.
    std::list<ripple::uint256> moduleLru;
    std::unordered_map<ripple::uint256, CachedModule> modules;

    static bool
    astImportsHostMemOrTable(WasmEdge_ASTModuleContext const* ast)
    {
        uint32_t const n = WasmEdge_ASTModuleListImportsLength(ast);
        if (n == 0)
            return false;
        std::vector<WasmEdge_ImportTypeContext const*> imps(n);
        uint32_t const got = WasmEdge_ASTModuleListImports(ast, imps.data(), n);
        for (uint32_t i = 0; i < got; ++i)
        {
            auto const ext = WasmEdge_ImportTypeGetExternalType(imps[i]);
            if (ext == WasmEdge_ExternalType_Memory ||
                ext == WasmEdge_ExternalType_Table)
                return true;
        }
        return false;
    }

    void
    touchModule(ripple::uint256 const& hash)
    {
        auto it = modules.find(hash);
        if (it != modules.end() && it->second.lru != moduleLru.begin())
            moduleLru.splice(moduleLru.begin(), moduleLru, it->second.lru);
    }

    void
    dropModule(ripple::uint256 const& hash)
    {
        auto it = modules.find(hash);
        if (it == modules.end())
            return;
        if (it->second.ast)
            WasmEdge_ASTModuleDelete(it->second.ast);
        moduleLru.erase(it->second.lru);
        modules.erase(it);
    }

    void
    evictModules()
    {
        while (modules.size() > maxCachedModules && !moduleLru.empty())
            dropModule(moduleLru.back());
    }

    CachedModule const*
    storeModule(
        ripple::uint256 const& hash,
        WasmEdge_ASTModuleContext* ast,
        ripple::uint256 const& bytesDigest)
    {
        dropModule(hash);
        bool const importsMemOrTab = astImportsHostMemOrTable(ast);
        moduleLru.push_front(hash);
        modules.emplace(
            hash,
            CachedModule{ast, bytesDigest, importsMemOrTab, moduleLru.begin()});
        evictModules();
        auto it = modules.find(hash);
        return it == modules.end() ? nullptr : &it->second;
    }

    bool
    ensure()
    {
        if (exec && store && stats && importObj && loader && validator)
            return true;
        if (!conf)
        {
            conf = WasmEdge_ConfigureCreate();
            if (!conf)
                return false;
            WasmEdge_ConfigureStatisticsSetInstructionCounting(conf, true);
        }
        if (!stats)
            stats = WasmEdge_StatisticsCreate();
        if (!exec && stats)
            exec = WasmEdge_ExecutorCreate(conf, stats);
        if (!store)
            store = WasmEdge_StoreCreate();
        if (!loader)
            loader = WasmEdge_LoaderCreate(conf);
        if (!validator)
            validator = WasmEdge_ValidatorCreate(conf);
        return exec && store && stats && loader && validator;
    }

    ~WasmThreadPool()
    {
        // B1: the store holds a non-owning reference to importObj. Destroy
        // exec and store first, then importObj, then cached ASTs, then support
        // contexts.
        if (exec)
            WasmEdge_ExecutorDelete(exec);
        if (store)
            WasmEdge_StoreDelete(store);
        if (importObj)
            WasmEdge_ModuleInstanceDelete(importObj);
        for (auto& [hash, cached] : modules)
        {
            if (cached.ast)
                WasmEdge_ASTModuleDelete(cached.ast);
        }
        if (stats)
            WasmEdge_StatisticsDelete(stats);
        if (loader)
            WasmEdge_LoaderDelete(loader);
        if (validator)
            WasmEdge_ValidatorDelete(validator);
        if (conf)
            WasmEdge_ConfigureDelete(conf);
    }
};

inline WasmThreadPool&
wasmThreadPool()
{
    thread_local WasmThreadPool pool;
    return pool;
}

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
    bool ownsImport = true;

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
            // Every instruction costs 1 in the default cost table and the
            // hook api functions are registered at no cost, so the cost of an
            // execution is its instruction count.
            WasmEdge_ConfigureStatisticsSetCostMeasuring(conf, true);
            ctx = WasmEdge_VMCreate(conf, NULL);
            if (!ctx)
                return;
            // Guards are enforced by the guard checker when a hook is set.
            // This is the backstop for a hook the checker was wrong about:
            // the VM ends the execution with an error at the limit, which is
            // handled as any other WASM_ERROR.
            WasmEdge_StatisticsSetCostLimit(
                WasmEdge_VMGetStatisticsContext(ctx),
                hook_api::max_execution_instructions);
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

    static void
    disableWasmLoggingOnce()
    {
        static std::once_flag wasmLogOnce;
        std::call_once(wasmLogOnce, []() { WasmEdge_LogOff(); });
    }

    static std::optional<std::string>
    getWasmError(std::string prefix, WasmEdge_Result& res)
    {
        if (WasmEdge_ResultOK(res))
            return {};

        const char* msg = WasmEdge_ResultGetMessage(res);
        return prefix + ": " + (msg ? msg : "unknown error");
    }

    static std::optional<std::string>
    validateWasm(const void* wasm, size_t len)
    {
        disableWasmLoggingOnce();

        WasmEdgeVM vm;

        if (!vm.sane())
            return "Could not create WASMEDGE instance";

        WasmEdge_Result res = WasmEdge_VMLoadWasmFromBuffer(
            vm.ctx, reinterpret_cast<const uint8_t*>(wasm), len);

        if (auto err = getWasmError("VMLoadWasmFromBuffer failed", res); err)
            return *err;

        res = WasmEdge_VMValidate(vm.ctx);

        if (auto err = getWasmError("VMValidate failed", res); err)
            return *err;

        return {};
    }

    // The pooled import module keeps its env memory and table across hooks.
    // Hooks cannot import them (the SetHook guard rejects non-function
    // imports), but clear them anyway so a future rule change cannot leak.
    static void
    resetHostImports(WasmEdge_ModuleInstanceContext* obj)
    {
        if (!obj)
            return;
        if (auto* mem = WasmEdge_ModuleInstanceFindMemory(obj, memName))
        {
            uint32_t const pages = WasmEdge_MemoryInstanceGetPageSize(mem);
            uint32_t const bytes = pages * 65536u;
            if (auto* ptr = WasmEdge_MemoryInstanceGetPointer(mem, 0, bytes))
                std::memset(ptr, 0, bytes);
        }
        if (auto* tab = WasmEdge_ModuleInstanceFindTable(obj, tableName))
        {
            uint32_t const n = WasmEdge_TableInstanceGetSize(tab);
            WasmEdge_Value const nullRef =
                WasmEdge_ValueGenNullRef(WasmEdge_RefType_FuncRef);
            for (uint32_t i = 0; i < n; ++i)
                WasmEdge_TableInstanceSetData(tab, nullRef, i);
        }
    }

    // B4: when this executor runs on the pooled import module (reuse on),
    // that module is registered on the pooled VM. A fresh VM must not link
    // the same host module instance, so build a private import module for
    // this run and destroy it after the temporary VM is gone.
    void
    executeFresh(
        const void* wasm,
        size_t len,
        bool callback,
        uint32_t wasmParam,
        beast::Journal const& j)
    {
        WasmEdge_ModuleInstanceContext* importForRun = this->importObj;
        WasmEdge_ModuleInstanceContext* privateImport = nullptr;
        if (!ownsImport)
        {
            privateImport = WasmEdge_ModuleInstanceCreate(exportName);
            if (!privateImport)
            {
                JLOG(j.warn()) << "HookError[" << HC_ACC()
                               << "]: Could not create WASMEDGE instance.";
                hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
                return;
            }
            buildImport(privateImport, hookHostBinding());
            importForRun = privateImport;
        }

        executeFreshOn(importForRun, wasm, len, callback, wasmParam, j);

        // executeFreshOn's temporary VM is destroyed before it returns, so
        // the private import is no longer referenced by any VM.
        if (privateImport)
            WasmEdge_ModuleInstanceDelete(privateImport);
    }

    void
    executeFreshOn(
        WasmEdge_ModuleInstanceContext* importForRun,
        const void* wasm,
        size_t len,
        bool callback,
        uint32_t wasmParam,
        beast::Journal const& j)
    {
        WasmEdgeVM vm;

        if (!vm.sane())
        {
            JLOG(j.warn()) << "HookError[" << HC_ACC()
                           << "]: Could not create WASMEDGE instance.";

            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            return;
        }

        WasmEdge_Result res =
            WasmEdge_VMRegisterModuleFromImport(vm.ctx, importForRun);

        if (auto err = getWasmError("Import phase failed", res); err)
        {
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            JLOG(j.trace()) << "HookError[" << HC_ACC() << "]: " << *err;
            return;
        }

        WasmEdge_Value params[1] = {WasmEdge_ValueGenI32((int64_t)wasmParam)};
        WasmEdge_Value returns[1];

        res = WasmEdge_VMRunWasmFromBuffer(
            vm.ctx,
            reinterpret_cast<const uint8_t*>(wasm),
            len,
            callback ? cbakFunctionName : hookFunctionName,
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
    }

    WasmThreadPool::CachedModule const*
    cachedModule(
        WasmThreadPool& pool,
        const void* wasm,
        size_t len,
        beast::Journal const& j)
    {
        // S2: the cache is keyed by hookHash only. That is sound because
        // hookHash is the hash of the installed hook bytes, so one hash
        // always names one byte string. As a cheap guard, remember a digest
        // of the bytes each AST was parsed from and, in debug builds or
        // under XAHAUD_WASM_VERIFY=1, re-parse if the bytes ever differ.
        auto const& hash = hookCtx.result.hookHash;
        // The digest is only computed when the check can run, so the default
        // release path pays nothing extra.
#if defined(NDEBUG)
        bool const checkBytes = wasmVerifyEnabled();
#else
        bool const checkBytes = true;
#endif
        ripple::uint256 bytesDigest{};
        auto digestBytes = [&]() {
            return ripple::sha512Half(
                ripple::Slice(static_cast<std::uint8_t const*>(wasm), len));
        };
        if (auto it = pool.modules.find(hash); it != pool.modules.end())
        {
            if (!checkBytes || it->second.bytesDigest == digestBytes())
            {
                pool.touchModule(hash);
                return &it->second;
            }
            JLOG(j.warn())
                << "HookError[" << HC_ACC()
                << "]: cached WASM module bytes differ from the hook bytes; "
                   "reparsing";
            pool.dropModule(hash);
        }

        WasmEdge_ASTModuleContext* ast = nullptr;
        WasmEdge_Result res = WasmEdge_LoaderParseFromBuffer(
            pool.loader,
            &ast,
            reinterpret_cast<const uint8_t*>(wasm),
            static_cast<uint32_t>(len));
        if (!WasmEdge_ResultOK(res) || !ast)
        {
            if (auto err = getWasmError("LoaderParseFromBuffer failed", res);
                err)
                JLOG(j.trace()) << "HookError[" << HC_ACC() << "]: " << *err;
            if (ast)
                WasmEdge_ASTModuleDelete(ast);
            return nullptr;
        }
        res = WasmEdge_ValidatorValidate(pool.validator, ast);
        if (!WasmEdge_ResultOK(res))
        {
            if (auto err = getWasmError("ValidatorValidate failed", res); err)
                JLOG(j.trace()) << "HookError[" << HC_ACC() << "]: " << *err;
            WasmEdge_ASTModuleDelete(ast);
            return nullptr;
        }
        if (checkBytes)
            bytesDigest = digestBytes();
        return pool.storeModule(hash, ast, bytesDigest);
    }

    void
    executeReused(
        const void* wasm,
        size_t len,
        bool callback,
        uint32_t wasmParam,
        beast::Journal const& j)
    {
        auto& pool = wasmThreadPool();
        if (!pool.ensure() || !pool.importObj)
        {
            JLOG(j.warn()) << "HookError[" << HC_ACC()
                           << "]: Could not create WASMEDGE instance.";
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            return;
        }

        if (!pool.importRegistered)
        {
            WasmEdge_Result reg = WasmEdge_ExecutorRegisterImport(
                pool.exec, pool.store, pool.importObj);
            if (auto err = getWasmError("Import phase failed", reg); err)
            {
                hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
                JLOG(j.trace()) << "HookError[" << HC_ACC() << "]: " << *err;
                return;
            }
            pool.importRegistered = true;
        }

        auto const* mod = cachedModule(pool, wasm, len, j);
        if (!mod || !mod->ast)
        {
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            return;
        }

        // Only zero host env.memory/env.table if this module actually imports
        // memory or table (valid hooks cannot, per SetHook guard).
        if (mod->importsHostMemOrTable)
            resetHostImports(pool.importObj);
        WasmEdge_StatisticsClear(pool.stats);

        // Fresh module instance per hook call from the already-validated AST.
        WasmEdge_ModuleInstanceContext* modInst = nullptr;
        WasmEdge_Result res = WasmEdge_ExecutorInstantiate(
            pool.exec, &modInst, pool.store, mod->ast);

        WasmEdge_Value params[1] = {WasmEdge_ValueGenI32((int64_t)wasmParam)};
        WasmEdge_Value returns[1];
        if (WasmEdge_ResultOK(res) && modInst)
        {
            auto* fnInst = WasmEdge_ModuleInstanceFindFunction(
                modInst, callback ? cbakFunctionName : hookFunctionName);
            if (!fnInst)
            {
                JLOG(j.warn()) << "HookError[" << HC_ACC()
                               << "]: WASM VM error: function not found";
                hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
                WasmEdge_ModuleInstanceDelete(modInst);
                return;
            }
            res = WasmEdge_ExecutorInvoke(
                pool.exec, fnInst, params, 1, returns, 1);
        }

        bool const okOrTerm = WasmEdge_ResultOK(res) ||
            (WasmEdge_ResultGetCategory(res) ==
                 WasmEdge_ResultGetCategory(WasmEdge_Result_Terminate) &&
             WasmEdge_ResultGetCode(res) ==
                 WasmEdge_ResultGetCode(WasmEdge_Result_Terminate));
        if (!okOrTerm)
        {
            if (auto err = getWasmError("WASM VM error", res); err)
                JLOG(j.warn()) << "HookError[" << HC_ACC() << "]: " << *err;
            hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            if (modInst)
                WasmEdge_ModuleInstanceDelete(modInst);
            return;
        }

        hookCtx.result.instructionCount =
            WasmEdge_StatisticsGetInstrCount(pool.stats);
        if (modInst)
            WasmEdge_ModuleInstanceDelete(modInst);
    }

    struct HookRunSnapshot
    {
        HookStateMap state;
        std::map<uint32_t, SlotEntry> slot;
        std::queue<uint32_t, std::list<uint32_t>> slot_free;
        uint32_t slot_counter = 0;
        uint16_t emit_nonce_counter = 0;
        uint16_t ledger_nonce_counter = 0;
        uint16_t rng_draws = 0;
        // B2: featureRNG state lives outside HookContext. rng_next() advances
        // sfRandomData on the ledger Random SLE and records the first-draw
        // state in ApplyViewImpl::randomData_.
        std::optional<ripple::Blob> randomSle;
        std::optional<uint256> viewRandomData;
        int64_t expected_etxn_count = -1;
        std::map<ripple::uint256, bool> nonce_used;
        uint32_t generation = 0;
        uint64_t burden = 0;
        FlatGuardMap guard_map;
        uint32_t guard_calls = 0;
        std::queue<
            std::shared_ptr<ripple::Transaction>,
            std::list<std::shared_ptr<ripple::Transaction>>>
            emittedTxn;
        uint16_t changedStateCount = 0;
        std::set<ripple::uint256> hookSkips;
        hook_api::ExitType exitType = hook_api::ExitType::ROLLBACK;
        std::string exitReason;
        int64_t exitCode = -1;
        uint64_t instructionCount = 0;
        uint32_t overrideCount = 0;
        // B3: hook_param_set changes the override map as well as the counter.
        std::map<
            ripple::uint256,
            std::map<std::vector<uint8_t>, std::vector<uint8_t>>>
            hookParamOverrides;
        bool foreignStateSetDisabled = false;
        bool executeAgainAsWeak = false;
        std::set<std::pair<AccountID, uint256>> foreignStateGrantCache;
    };

    static HookRunSnapshot
    captureRun(HookContext const& ctx)
    {
        HookRunSnapshot snap;
        snap.state = ctx.result.stateMap;
        snap.slot = ctx.slot;
        snap.slot_free = ctx.slot_free;
        snap.slot_counter = ctx.slot_counter;
        snap.emit_nonce_counter = ctx.emit_nonce_counter;
        snap.ledger_nonce_counter = ctx.ledger_nonce_counter;
        snap.rng_draws = ctx.rng_draws;
        {
            auto& view = ctx.applyCtx.view();
            if (auto const sle = view.peek(keylet::random()))
            {
                Serializer s;
                sle->add(s);
                snap.randomSle = s.peekData();
            }
            if (auto const* avi = dynamic_cast<ApplyViewImpl const*>(&view))
                snap.viewRandomData = avi->getRandomData();
        }
        snap.expected_etxn_count = ctx.expected_etxn_count;
        snap.nonce_used = ctx.nonce_used;
        snap.generation = ctx.generation;
        snap.burden = ctx.burden;
        snap.guard_map = ctx.guard_map;
        snap.guard_calls = ctx.guard_calls;
        snap.emittedTxn = ctx.result.emittedTxn;
        snap.changedStateCount = ctx.result.changedStateCount;
        snap.hookSkips = ctx.result.hookSkips;
        snap.exitType = ctx.result.exitType;
        snap.exitReason = ctx.result.exitReason;
        snap.exitCode = ctx.result.exitCode;
        snap.instructionCount = ctx.result.instructionCount;
        snap.overrideCount = ctx.result.overrideCount;
        snap.hookParamOverrides = ctx.result.hookParamOverrides;
        snap.foreignStateSetDisabled = ctx.result.foreignStateSetDisabled;
        snap.executeAgainAsWeak = ctx.result.executeAgainAsWeak;
        snap.foreignStateGrantCache = ctx.result.foreignStateGrantCache;
        return snap;
    }

    static void
    restoreRun(HookContext& ctx, HookRunSnapshot const& snap)
    {
        ctx.result.stateMap = snap.state;
        ctx.slot = snap.slot;
        ctx.slot_free = snap.slot_free;
        ctx.slot_counter = snap.slot_counter;
        ctx.emit_nonce_counter = snap.emit_nonce_counter;
        ctx.ledger_nonce_counter = snap.ledger_nonce_counter;
        ctx.rng_draws = snap.rng_draws;
        {
            auto& view = ctx.applyCtx.view();
            auto sle = view.peek(keylet::random());
            if (snap.randomSle && sle)
            {
                Serializer s;
                sle->add(s);
                if (s.peekData() != *snap.randomSle)
                {
                    SerialIter sit(
                        snap.randomSle->data(), snap.randomSle->size());
                    *sle = SLE(sit, sle->key());
                    view.update(sle);
                }
            }
            else if (!snap.randomSle && sle)
            {
                // The Random SLE did not exist before this run.
                view.erase(sle);
            }
            if (auto* avi = dynamic_cast<ApplyViewImpl*>(&view))
                avi->restoreRandomData(snap.viewRandomData);
        }
        ctx.expected_etxn_count = snap.expected_etxn_count;
        ctx.nonce_used = snap.nonce_used;
        ctx.generation = snap.generation;
        ctx.burden = snap.burden;
        ctx.guard_map = snap.guard_map;
        ctx.guard_calls = snap.guard_calls;
        ctx.result.emittedTxn = snap.emittedTxn;
        ctx.result.changedStateCount = snap.changedStateCount;
        ctx.result.hookSkips = snap.hookSkips;
        ctx.result.exitType = snap.exitType;
        ctx.result.exitReason = snap.exitReason;
        ctx.result.exitCode = snap.exitCode;
        ctx.result.instructionCount = snap.instructionCount;
        ctx.result.overrideCount = snap.overrideCount;
        ctx.result.hookParamOverrides = snap.hookParamOverrides;
        ctx.result.foreignStateSetDisabled = snap.foreignStateSetDisabled;
        ctx.result.executeAgainAsWeak = snap.executeAgainAsWeak;
        ctx.result.foreignStateGrantCache = snap.foreignStateGrantCache;
    }

    static std::vector<ripple::Blob>
    emittedBlobs(std::queue<
                 std::shared_ptr<ripple::Transaction>,
                 std::list<std::shared_ptr<ripple::Transaction>>> q)
    {
        std::vector<ripple::Blob> out;
        while (!q.empty())
        {
            auto const& tx = q.front();
            if (tx && tx->getSTransaction())
                out.push_back(
                    tx->getSTransaction()->getSerializer().peekData());
            q.pop();
        }
        return out;
    }

    // S5: slot_free is a queue; compare it as a sorted vector.
    static std::vector<uint32_t>
    sortedSlots(std::queue<uint32_t, std::list<uint32_t>> q)
    {
        std::vector<uint32_t> out;
        while (!q.empty())
        {
            out.push_back(q.front());
            q.pop();
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    static bool
    sameRun(HookRunSnapshot const& a, HookRunSnapshot const& b)
    {
        if (a.state != b.state ||
            a.state.modified_entry_count != b.state.modified_entry_count)
            return false;
        if (a.slot.size() != b.slot.size())
            return false;
        for (auto const& [k, v] : a.slot)
        {
            auto it = b.slot.find(k);
            if (it == b.slot.end())
                return false;
            auto const& o = it->second;
            if (bool(v.storage) != bool(o.storage))
                return false;
            if (v.storage &&
                v.storage->getSerializer().peekData() !=
                    o.storage->getSerializer().peekData())
                return false;
            if (bool(v.entry) != bool(o.entry))
                return false;
            if (v.entry)
            {
                // NEW-2: add(Serializer&) writes only the field contents,
                // not which field or type it is, so compare those too.
                if (v.entry->getFName() != o.entry->getFName() ||
                    v.entry->getSType() != o.entry->getSType())
                    return false;
                Serializer sa, sb;
                v.entry->add(sa);
                o.entry->add(sb);
                if (sa.peekData() != sb.peekData())
                    return false;
            }
        }
        return sortedSlots(a.slot_free) == sortedSlots(b.slot_free) &&
            a.slot_counter == b.slot_counter &&
            a.emit_nonce_counter == b.emit_nonce_counter &&
            a.ledger_nonce_counter == b.ledger_nonce_counter &&
            a.rng_draws == b.rng_draws && a.randomSle == b.randomSle &&
            a.viewRandomData == b.viewRandomData &&
            a.expected_etxn_count == b.expected_etxn_count &&
            a.nonce_used == b.nonce_used && a.generation == b.generation &&
            a.burden == b.burden && a.guard_map == b.guard_map &&
            a.guard_calls == b.guard_calls &&
            emittedBlobs(a.emittedTxn) == emittedBlobs(b.emittedTxn) &&
            a.changedStateCount == b.changedStateCount &&
            a.hookSkips == b.hookSkips && a.exitType == b.exitType &&
            a.exitReason == b.exitReason && a.exitCode == b.exitCode &&
            a.instructionCount == b.instructionCount &&
            a.overrideCount == b.overrideCount &&
            a.hookParamOverrides == b.hookParamOverrides &&
            a.foreignStateSetDisabled == b.foreignStateSetDisabled &&
            a.executeAgainAsWeak == b.executeAgainAsWeak &&
            a.foreignStateGrantCache == b.foreignStateGrantCache;
    }

    void
    executeWasm(
        const void* wasm,
        size_t len,
        bool callback,
        uint32_t wasmParam,
        beast::Journal const& j)
    {
        XRPL_ASSERT(
            !spent,
            "HookExecutor::executeWasm : HookExecutor can only execute once");

        spent = true;

        JLOG(j.trace()) << "HookInfo[" << HC_ACC()
                        << "]: creating wasm instance";

        disableWasmLoggingOnce();

        auto& binding = hookHostBinding();
        HookContext* previous = binding.ctx;
        binding.ctx = &hookCtx;
        struct Unbind
        {
            HookHostBinding& binding;
            HookContext* previous;
            ~Unbind()
            {
                binding.ctx = previous;
            }
        } unbind{binding, previous};

        if (wasmVerifyEnabled() && !ownsImport)
        {
            HookRunSnapshot const before = captureRun(hookCtx);
            executeReused(wasm, len, callback, wasmParam, j);
            HookRunSnapshot const reused = captureRun(hookCtx);
            restoreRun(hookCtx, before);
            executeFresh(wasm, len, callback, wasmParam, j);
            HookRunSnapshot const fresh = captureRun(hookCtx);
            if (!sameRun(reused, fresh))
            {
                JLOG(j.fatal())
                    << "HookError[" << HC_ACC()
                    << "]: reused WASM execution differed from fresh execution";
                std::fprintf(stderr, "wasm reuse verify mismatch\n");
                // NEW-2: do not leave the fresh leg's state behind; rewind
                // to the state from before either leg ran, then fail.
                restoreRun(hookCtx, before);
                hookCtx.result.exitType = hook_api::ExitType::WASM_ERROR;
            }
            else if (wasmReuseEnabled())
            {
                restoreRun(hookCtx, reused);
            }
        }
        else if (wasmReuseEnabled() && !ownsImport)
            executeReused(wasm, len, callback, wasmParam, j);
        else
            executeFresh(wasm, len, callback, wasmParam, j);
    }

    void
    buildImport(WasmEdge_ModuleInstanceContext* obj, HookHostBinding& binding)
    {
#pragma push_macro("HOOK_API_DEFINITION")
#undef HOOK_API_DEFINITION

#define HOOK_WRAP_PARAMS(...) __VA_ARGS__
#define HOOK_API_DEFINITION(RETURN_TYPE, FUNCTION_NAME, PARAMS_TUPLE, ...) \
    ADD_HOOK_FUNCTION(FUNCTION_NAME, binding);

#include <xrpl/hook/hook_api.macro>

#undef HOOK_API_DEFINITION
#undef HOOK_WRAP_PARAMS
#pragma pop_macro("HOOK_API_DEFINITION")

        WasmEdge_TableInstanceContext* hostTable =
            WasmEdge_TableInstanceCreate(tableType);
        WasmEdge_ModuleInstanceAddTable(obj, tableName, hostTable);
        WasmEdge_MemoryInstanceContext* hostMem =
            WasmEdge_MemoryInstanceCreate(memType);
        WasmEdge_ModuleInstanceAddMemory(obj, memName, hostMem);
    }

    HookExecutor(HookContext& ctx) : hookCtx(ctx), importObj(nullptr)
    {
        ctx.module = this;
        auto& binding = hookHostBinding();
        // S3: verification only compares the reused path against a fresh
        // run, so with reuse disabled it silently does nothing. Say so once.
        if (wasmVerifyEnabled() && !wasmReuseEnabled())
        {
            static std::once_flag verifyNoReuseOnce;
            std::call_once(verifyNoReuseOnce, [&ctx]() {
                JLOG(ctx.j.warn())
                    << "XAHAUD_WASM_VERIFY=1 has no effect because "
                       "XAHAUD_WASM_REUSE=0 disables WASM reuse; hooks run "
                       "once on the fresh path and nothing is compared";
                std::fprintf(
                    stderr,
                    "warning: XAHAUD_WASM_VERIFY=1 has no effect because "
                    "XAHAUD_WASM_REUSE=0 disables WASM reuse\n");
            });
        }
        if (wasmReuseEnabled())
        {
            auto& pool = wasmThreadPool();
            if (!pool.importObj)
            {
                pool.importObj = WasmEdge_ModuleInstanceCreate(exportName);
                importObj = pool.importObj;
                if (pool.importObj)
                    buildImport(pool.importObj, binding);
            }
            importObj = pool.importObj;
            ownsImport = false;
        }
        else
        {
            importObj = WasmEdge_ModuleInstanceCreate(exportName);
            ownsImport = true;
            buildImport(importObj, binding);
        }
    }

    ~HookExecutor()
    {
        if (ownsImport && importObj)
            WasmEdge_ModuleInstanceDelete(importObj);
    };
};

}  // namespace hook

#endif
