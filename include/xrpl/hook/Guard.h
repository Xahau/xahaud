#ifndef HOOK_GUARD_INCLUDED
#define HOOK_GUARD_INCLUDED 1
#include "Enum.h"
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <stack>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using GuardLog =
    std::optional<std::reference_wrapper<std::basic_ostream<char>>>;

#define DEBUG_GUARD 0
#define DEBUG_GUARD_VERBOSE 0
#define DEBUG_GUARD_VERY_VERBOSE 0

#define GUARDLOG(logCode)                                                    \
    if (!guardLog)                                                           \
    {                                                                        \
    }                                                                        \
    else                                                                     \
        (*guardLog).get() << "HookSet(" << logCode << ")[" << guardLogAccStr \
                          << "]: "

// web assembly contains a lot of run length encoding in LEB128 format
// An encoding that does not fit in 64 bits is refused, rather than shifted
// by 64 or more, which is undefined behaviour.
inline uint64_t
parseLeb128(
    std::vector<unsigned char> const& buf,
    std::size_t start_offset,
    std::size_t* end_offset)
{
    uint64_t val = 0, shift = 0;
    std::size_t i = start_offset;

    while (i < buf.size())
    {
        uint64_t const b = (uint64_t)(buf[i]);
        ++i;

        // the tenth byte holds bit 63 only
        if (shift > 63 || (shift == 63 && (b & 0x7EU)))
            throw std::overflow_error{"leb128 overflow"};

        val |= (b & 0x7FU) << shift;

        if (b & 0x80U)
        {
            shift += 7;
            if (!(i < buf.size()))
                throw std::length_error{"leb128 short or invalid"};
            continue;
        }
        *end_offset = i;
        return val;
    }
    return 0;
}

inline uint64_t
parseLeb128(
    std::vector<unsigned char> const& buf,
    int start_offset,
    int* end_offset)
{
    if (start_offset < 0)
        throw std::length_error{"leb128 negative offset"};
    std::size_t end = static_cast<std::size_t>(start_offset);
    uint64_t const val =
        parseLeb128(buf, static_cast<std::size_t>(start_offset), &end);
    if (end > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::overflow_error{"leb128 offset overflow"};
    if (end != static_cast<std::size_t>(start_offset))
        *end_offset = static_cast<int>(end);
    return val;
}

// As for parseLeb128. The value is sign extended from the top of its last
// group.
inline int64_t
parseSignedLeb128(
    std::vector<unsigned char> const& buf,
    std::size_t start_offset,
    std::size_t* end_offset)
{
    uint64_t val = 0, shift = 0;
    std::size_t i = start_offset;

    while (i < buf.size())
    {
        uint64_t const b = (uint64_t)(buf[i]);
        ++i;

        // the tenth byte holds bit 63 and six bits of sign extension,
        // which must all agree with it
        if (shift > 63 ||
            (shift == 63 && (b & 0x7FU) != 0x00U && (b & 0x7FU) != 0x7FU))
            throw std::overflow_error{"leb128 overflow"};

        val |= (b & 0x7FU) << shift;
        shift += 7;

        if (b & 0x80U)
        {
            if (!(i < buf.size()))
                throw std::length_error{"leb128 short or invalid"};
            continue;
        }
        *end_offset = i;
        if (shift < 64 && (b & 0x40U))
            val |= (~uint64_t{0} << shift);
        return static_cast<int64_t>(val);
    }
    return 0;
}

inline int64_t
parseSignedLeb128(
    std::vector<unsigned char> const& buf,
    int start_offset,
    int* end_offset)
{
    if (start_offset < 0)
        throw std::length_error{"leb128 negative offset"};
    std::size_t end = static_cast<std::size_t>(start_offset);
    int64_t const val =
        parseSignedLeb128(buf, static_cast<std::size_t>(start_offset), &end);
    if (end > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::overflow_error{"leb128 offset overflow"};
    if (end != static_cast<std::size_t>(start_offset))
        *end_offset = static_cast<int>(end);
    return val;
}

// this macro will return temMALFORMED if i ever exceeds the end of the hook
#define CHECK_SHORT_HOOK()                                               \
    {                                                                    \
        if (i >= wasm.size())                                            \
        {                                                                \
            GUARDLOG(hook::log::SHORT_HOOK)                              \
                << "Malformed transaction: Hook truncated or otherwise " \
                   "invalid. "                                           \
                << "SetHook.cpp:" << __LINE__ << "\n";                   \
            return {};                                                   \
        }                                                                \
    }

#define REQUIRE(x)                                                       \
    {                                                                    \
        if (i + (x) > wasm.size())                                       \
        {                                                                \
            GUARDLOG(hook::log::SHORT_HOOK)                              \
                << "Malformed transaction: Hook truncated or otherwise " \
                   "invalid. "                                           \
                << "SetHook.cpp:" << __LINE__ << "\n";                   \
            return {};                                                   \
        }                                                                \
    }

#define ADVANCE(x) \
    {              \
        i += (x);  \
    }

#define LEB() parseLeb128(wasm, i, &i)

#define SIGNED_LEB() parseSignedLeb128(wasm, i, &i)

#define GUARD_ERROR(msg)                                                      \
    {                                                                         \
        char hex[64];                                                         \
        hex[0] = '\0';                                                        \
        snprintf(hex, 64, "%x", i);                                           \
        GUARDLOG(hook::log::GUARD_MISSING)                                    \
            << "GuardCheck " << (msg) << " "                                  \
            << "codesec: " << codesec << " hook byte offset: " << i << " [0x" \
            << hex << "]\n";                                                  \
        return {};                                                            \
    }

struct WasmBlkInf
{
    uint32_t sanity_check;
    uint32_t iteration_bound;
    uint32_t instruction_count;
    uint32_t execution_cost;
    WasmBlkInf* parent;
    std::vector<WasmBlkInf*> children;
    uint32_t start_byte;
    bool is_root;

    WasmBlkInf(
        uint32_t iteration_bound_,
        uint32_t instruction_count_,
        WasmBlkInf* parent_,
        uint32_t start_byte_,
        bool is_root_ = false)
        : sanity_check(0x1234ABCDU)
        , iteration_bound(iteration_bound_)
        , instruction_count(instruction_count_)
        , execution_cost(0)
        , parent(parent_)
        , children({})
        , start_byte(start_byte_)
        , is_root(is_root_)
    {
        // all done by the above
    }

    WasmBlkInf*
    add_child(uint32_t iteration_bound, uint32_t start_byte)
    {
        WasmBlkInf* child =
            new WasmBlkInf(iteration_bound, 0, this, start_byte, false);
        children.push_back(child);
        return child;
    }

    // Not recursive: blocks may be nested tens of thousands deep before the
    // nesting limit is applied, and freeing them one stack frame per level
    // can run a small stack (a coroutine, a non-main thread) out of space.
    ~WasmBlkInf()
    {
        std::vector<WasmBlkInf*> pending;
        pending.swap(children);
        while (!pending.empty())
        {
            WasmBlkInf* blk = pending.back();
            pending.pop_back();
            pending.insert(
                pending.end(), blk->children.begin(), blk->children.end());
            blk->children.clear();
            delete blk;
        }
    }
};

#define PRINT_WCE(x)                                                           \
    {                                                                          \
        if (DEBUG_GUARD)                                                       \
            printf(                                                            \
                "%llx:: [%u]%.*swce=%ld | start=%x instcount=%u guard=%u, "    \
                "parent_guard=%d, multiplier=%g parentptr=%llx\n",             \
                &blk,                                                          \
                x,                                                             \
                level,                                                         \
                "                                                            " \
                "                      ",                                      \
                instruction_count,                                             \
                blk->start_byte,                                               \
                blk->instruction_count,                                        \
                blk->iteration_bound,                                          \
                (blk->parent != 0 ? blk->parent->iteration_bound : -1),        \
                multiplier,                                                    \
                &(blk->parent));                                               \
    }
// compute worst case execution time
inline std::pair<uint64_t, uint64_t>
compute_wce(
    const WasmBlkInf* blk,
    int level,
    int max_level,
    bool* recursion_limit_reached)
{
    if (level > max_level)
    {
        *recursion_limit_reached = true;
        return {0, 0};
    }

    if (blk->sanity_check != 0x1234ABCDU)
    {
        printf("!!! sanity check failed\n");
        *recursion_limit_reached = true;
        return {(uint64_t)-1, (uint64_t)-1};
    }

    WasmBlkInf const* parent = blk->parent;

    if (parent && parent->sanity_check != 0x1234ABCDU)
    {
        printf("!!! parent sanity check failed\n");
        *recursion_limit_reached = true;
        return {(uint64_t)-1, (uint64_t)-1};
    }

    uint64_t instruction_count = blk->instruction_count;
    uint64_t execution_cost = blk->execution_cost;
    double multiplier = 1.0;

    if (blk->children.size() > 0)
        for (auto const& child : blk->children)
        {
            auto [child_instruction_count, child_execution_cost] = compute_wce(
                child, level + 1, max_level, recursion_limit_reached);
            instruction_count += child_instruction_count;
            execution_cost += child_execution_cost;
        }

    if (parent == 0 ||
        parent->iteration_bound ==
            0)  // this condtion should never occur [defensively programmed]
    {
        PRINT_WCE(1);
        return {instruction_count, execution_cost};
    }

    // if the block has a parent then the quotient of its guard and its parent's
    // guard gives us the loop iterations and thus the multiplier for the
    // instruction count
    multiplier =
        ((double)(blk->iteration_bound)) / ((double)(parent->iteration_bound));

    instruction_count *= multiplier;
    if (instruction_count < 1.0)
        instruction_count = 1.0;

    // the loop multiplier must apply to the execution cost as well, otherwise
    // an api call inside a loop is only ever charged for a single iteration.
    // It is applied in integers and rounded up: the ancestors multiply the
    // result by the parent's bound again, so rounding down here would leave up
    // to that many units uncharged.
    execution_cost =
        (execution_cost * blk->iteration_bound + parent->iteration_bound - 1) /
        parent->iteration_bound;
    if (execution_cost < 1)
        execution_cost = 1;

    PRINT_WCE(3);
    return {instruction_count, execution_cost};
};

// checks the WASM binary for the appropriate required _g guard calls and
// rejects it if they are not found start_offset is where the codesection or
// expr under analysis begins and end_offset is where it ends returns {worst
// case instruction count} if valid or {} if invalid may throw overflow_error,
// length_error
//
// The VM does not hold a function body to its declared size: it reads
// instructions until the `end` that closes the body, wherever that is. So the
// body is only accepted if that `end` is the last byte before end_offset,
// which makes what is checked here exactly what the VM will run.
//
// With structureOnly set, only that is checked: instructions are decoded so
// the end of the body can be found, but none of the guard rules are applied
// and no worst case is computed (0 is returned). See validateCodeStructure.
inline std::optional<uint64_t>  // count or cost depending on returnCost
check_guard(
    std::vector<uint8_t> const& wasm,
    int codesec,
    int start_offset,
    int end_offset,
    int guard_func_idx,
    int last_import_idx,
    GuardLog guardLog,
    std::string guardLogAccStr,
    bool returnCost,
    /* RH NOTE:
     * rules version is a bit field, so rule update 1 is 0x01, update 2 is 0x02
     * and update 3 is 0x04 ideally at rule version 3 all bits so far are set
     * (0b111) so the ruleVersion = 7, however if a specific rule update must be
     * rolled back due to unforeseen behaviour then this may no longer be the
     * case. using a bit field here leaves us flexible to rollback changes that
     * might have unforeseen consequences, without also rolling back further
     * changes that are fine.
     */
    uint64_t rulesVersion = 0,
    bool structureOnly = false)
{
#define MAX_GUARD_CALLS 1024
    uint32_t guard_count = 0;

    // set once the `end` closing the function body is found at end_offset
    bool closed = false;

    if (DEBUG_GUARD)
        printf(
            "\ncheck_guard called with "
            "codesec=%d start_offset=%d end_offset=%d guard_func_idx=%d "
            "last_import_idx=%d\n",
            codesec,
            start_offset,
            end_offset,
            guard_func_idx,
            last_import_idx);

    if (end_offset == 0)
        end_offset = static_cast<int>(wasm.size());
    if (start_offset < 0 || end_offset < 0 || start_offset > end_offset ||
        static_cast<std::size_t>(end_offset) > wasm.size())
    {
        GUARDLOG(hook::log::SHORT_HOOK)
            << "Malformed transaction: Hook function bounds invalid.\n";
        return {};
    }
    int block_depth = 0;

    int const max_level = (rulesVersion & hook_api::GuardRuleDepth32) ? 32 : 16;

    // the root node is constructed in a unique ptr, which will cause its
    // destructor to be called when the function exits. The destructor of the
    // root node will free all heap allocated descendants.
    // WasmBlkInf(uint32_t iteration_bound_, uint32_t instruction_count_,
    //        WasmBlkInf* parent_, uint32_t start_byte_, bool is_root_ = false)
    //        :
    std::unique_ptr<WasmBlkInf> root =
        std::make_unique<WasmBlkInf>(1, 0, (WasmBlkInf*)0, start_offset, true);

    WasmBlkInf* current = &(*root);

    // whether the function contains a loop, see the use below
    bool has_loop = false;

    if (DEBUG_GUARD)
        printf("\n\n\nstart of guard analysis for codesec %d\n", codesec);

    for (int i = start_offset; i < end_offset;)
    {
        if (DEBUG_GUARD_VERY_VERBOSE)
        {
            printf("->");
            for (int z = i; z < 16 + i && z < end_offset; ++z)
                printf("%02X", wasm[z]);
            printf("\n");
        }

        REQUIRE(1);
        uint8_t instr = wasm[i];
        ADVANCE(1);

        current->instruction_count++;
        current->execution_cost++;

        // unreachable and nop instructions
        if (instr == 0x00U ||  // unreachable
            instr == 0x01U ||  // nop
            instr == 0x05U)    // else
            continue;

        if (instr == 0x02U ||  // block
            instr == 0x03U ||  // loop
            instr == 0x04U)    // if
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "%s instruction at %d [%x]\n",
                    (instr == 0x02U ? "Block"
                                    : (instr == 0x03U ? "Loop" : "If")),
                    i,
                    i);

            // there must be at least a one byte block return type here
            REQUIRE(1);

            // discard the block return type
            uint8_t block_type = wasm[i];
            if ((rulesVersion & hook_api::GuardRuleNoFloat) &&
                (block_type == 0x7CU || block_type == 0x7DU ||
                 block_type == 0x7BU))
                GUARD_ERROR(
                    "Floating-point and SIMD block types are not allowed.");
            if ((block_type >= 0x7CU && block_type <= 0x7FU) ||
                block_type == 0x7BU || block_type == 0x70U ||
                block_type == 0x7BU || block_type == 0x40U ||
                block_type == 0x6FU)
            {
                ADVANCE(1);
            }
            else
            {
                // A type index, which is never negative. A negative value here
                // can be a value type spelled in more than one byte, e.g.
                // FC 7F for f64, which the check above does not see.
                int64_t const type_idx = SIGNED_LEB();
                if ((rulesVersion & hook_api::GuardRuleNoFloat) && type_idx < 0)
                    GUARD_ERROR("Invalid block type.");
            }

            uint32_t iteration_bound =
                (current->parent == 0 ? 1 : current->iteration_bound);
            if (instr == 0x03U && !structureOnly)
            {
                // now look for the guard call
                // this comprises 3 web assembly instructions, as per below
                // example 0001d8: 41 81 80 90 01             |   i32.const
                // 2359297 0001dd: 41 15                      |   i32.const 21
                // 0001df: 10 06                      |   call 6 <env._g>

                // first i32
                REQUIRE(1);
                if (wasm[i] != 0x41U)
                    GUARD_ERROR(
                        "Missing first i32.const after loop instruction");
                ADVANCE(1);
                SIGNED_LEB();  // this is the ID, we don't need it here

                // second i32
                REQUIRE(1);
                if (wasm[i] != 0x41U)
                    GUARD_ERROR(
                        "Missing second i32.const after loop instruction");
                ADVANCE(1);
                // second param is the iteration bound, which is important
                // here. i32.const takes a signed LEB128. Read as unsigned, a
                // negative constant looks like a small bound here while _g
                // is passed that constant as a uint32_t at runtime, i.e. a
                // bound of up to 2^32 - 1.
                int64_t const bound = SIGNED_LEB();
                if (bound < 1 || bound > hook_api::max_guard_iterations)
                    GUARD_ERROR(
                        "Guard call maxiter must be a constant between 1 "
                        "and 65535.");
                iteration_bound = static_cast<uint32_t>(bound);

                // guard call
                REQUIRE(1);
                if (wasm[i] != 0x10U)
                    GUARD_ERROR(
                        "Missing call to _g after first and second i32.const "
                        "at loop start");
                ADVANCE(1);
                uint64_t call_func_idx = LEB();  // the function being called
                                                 // *must* be the _g function

                if (iteration_bound == 0)
                    GUARD_ERROR("Guard call cannot specify 0 maxiter.");

                if (call_func_idx != guard_func_idx)
                    GUARD_ERROR(
                        "Call after first and second i32.const at loop start "
                        "was not _g");

                if (guard_count++ > MAX_GUARD_CALLS)
                    GUARD_ERROR("Too many guard calls! Limit is 1024");
            }

            // enforce the nesting limit while parsing, so that the depth of
            // the block tree is always bounded. This is a guard rule: with
            // structureOnly set the rules version is not known, and applying
            // the lower limit would refuse installed hooks that are valid
            // under fixGuardDepth32.
            if (!structureOnly && block_depth >= max_level)
            {
                GUARDLOG(hook::log::NESTING_LIMIT)
                    << "GuardCheck "
                    << "Maximum allowable depth of blocks reached ("
                    << max_level
                    << " levels). Flatten your loops and conditions!.\n";
                return {};
            }

            current = current->add_child(iteration_bound, i);
            block_depth++;

            if (instr == 0x03U)
            {
                // the three loop-head guard instructions consumed above
                // (i32.const, i32.const, call _g) run on every iteration, so
                // charge them to the loop block itself, where the loop
                // multiplier applies. instruction_count is deliberately left
                // untouched: it feeds the 0xFFFF limit and the V1 fee.
                current->execution_cost +=
                    hook_api::loop_head_guard_instructions +
                    hook_api::api_call_cost;
                has_loop = true;
            }
            continue;
        }

        if (instr == 0x0BU)  // block end
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - block end instruction at %d [%x]\n", i, i);

            block_depth--;
            current = current->parent;
            if (current == 0 && block_depth == -1 && (i == end_offset))
            {
                closed = true;
                break;  // codesec end
            }
            else if (current == 0)
            {
                GUARD_ERROR("Illegal block end (current==0)");
            }
            else if (block_depth < 0)
            {
                GUARD_ERROR("Illegal block end (block_depth<0)");
            }

            if (current->sanity_check != 0x1234ABCDU)
            {
                GUARD_ERROR("Sanity check failed (bad pointer)");
            }
            continue;
        }

        if (instr == 0x0CU ||  // br
            instr == 0x0DU)    // br_if
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - %s instruction at %d [%x]\n",
                    (instr == 0x0CU ? "br" : "br_if"),
                    i,
                    i);

            REQUIRE(1);
            LEB();
            continue;
        }

        if (instr == 0x0EU)  // br_table
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - br_table instruction at %d [%x]\n", i, i);

            // not narrowed to int: a count that came out negative would skip
            // labels that the VM reads
            uint64_t const vec_count = LEB();
            // Each label is at least one byte, so a count larger than what is
            // left of the body can never be valid. Refuse it here rather than
            // reading labels out of whatever follows the body.
            if (i > end_offset ||
                vec_count > static_cast<uint64_t>(end_offset - i))
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook truncated or otherwise "
                       "invalid. Hook br_table label count exceeds function "
                       "body.\n";
                return {};
            }
            for (uint64_t v = 0; v < vec_count; ++v)
            {
                REQUIRE(1);
                LEB();
            }
            REQUIRE(1);
            LEB();
            continue;
        }

        if (instr == 0x0FU)  // return
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - return instruction at %d [%x]\n", i, i);
            continue;
        }

        if (instr == 0x10U)  // call
        {
            REQUIRE(1);
            uint64_t callee_idx = LEB();
            if (structureOnly)
                continue;

            // disallow calling of user defined functions inside a hook
            if (last_import_idx < 0 ||
                callee_idx > static_cast<uint64_t>(last_import_idx))
            {
                GUARDLOG(hook::log::CALL_ILLEGAL)
                    << "GuardCheck "
                    << "Hook calls a function outside of the whitelisted "
                       "imports "
                    << "codesec: " << codesec << " hook byte offset: " << i
                    << "\n";

                return {};
            }

            // enforce guard call limit
            if (callee_idx == guard_func_idx)
            {
                if (guard_count++ > MAX_GUARD_CALLS)
                    GUARD_ERROR("Too many guard calls! Limit is 1024");
            }

            // every import (including _g) is a hook api call
            current->execution_cost += hook_api::api_call_cost;

            continue;
        }

        if (instr == 0x11U)  // call indirect
        {
            if (structureOnly)
            {
                // type index, table index
                REQUIRE(1);
                LEB();
                REQUIRE(1);
                LEB();
                continue;
            }

            GUARDLOG(hook::log::CALL_INDIRECT)
                << "GuardCheck "
                << "Call indirect detected and is disallowed in hooks "
                << "codesec: " << codesec << " hook byte offset: " << i << "\n";
            return {};
        }

        // reference instructions
        if (instr >= 0xD0U && instr <= 0xD2)
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - reference instruction at %d [%x]\n", i, i);

            if (instr == 0x0D0U)
            {
                REQUIRE(1);
                // if it's a ref type it's a single byte
                if (!(wasm[i] == 0x70U || wasm[i] == 0x6FU))
                    GUARD_ERROR("Invalid reftype in 0xD0 instruction");
                ADVANCE(1);
            }
            else if (instr == 0x0D2U)
            {
                REQUIRE(1);
                LEB();
            }

            continue;
        }

        // parametric instructions
        if (instr == 0x1AU ||  // drop
            instr == 0x1BU ||  // select
            instr == 0x1CU)    // select t*
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - parametric instruction at %d [%x]\n",
                    i,
                    i);

            if (instr == 0x1CU)  // select t*
            {
                REQUIRE(1);
                uint64_t vec_count = LEB();
                for (uint64_t n = 0; n < vec_count; ++n)
                {
                    REQUIRE(1);
                    uint8_t v = wasm[i];
                    if ((rulesVersion & hook_api::GuardRuleNoFloat) &&
                        (v == 0x7CU || v == 0x7DU || v == 0x7BU))
                        GUARD_ERROR(
                            "Floating-point and SIMD select types are not "
                            "allowed.");
                    if ((v >= 0x7BU && v <= 0x7FU) || v == 0x70U || v == 0x6FU)
                    {
                        // fine
                    }
                    else
                        GUARD_ERROR("Invalid value type in select t* vector");
                    ADVANCE(1);
                }
            }
            continue;
        }

        // variable instructions
        if (instr >= 0x20U && instr <= 0x24U)
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - variable instruction at %d [%x]\n", i, i);

            REQUIRE(1);
            LEB();
            continue;
        }

        // table instructions + 0xFC instructions
        if (instr == 0x25U ||  // table.get
            instr == 0x26U ||  // table.set
            instr == 0xFCU)
        {
            REQUIRE(1);
            if (instr != 0xFCU)
            {
                if (DEBUG_GUARD_VERBOSE)
                    printf(
                        "Guard checker - table instruction at %d [%x]\n", i, i);
                LEB();
                continue;
            }

            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - 0xFC instruction at %d [%x]\n", i, i);

            uint64_t fc_type = LEB();
            REQUIRE(1);

            if (fc_type >= 12 && fc_type <= 17)  // table instructions
            {
                // table.init, table.copy, table.grow and table.fill each do
                // an amount of work chosen at runtime, which the instruction
                // count cannot account for. Hooks cannot make indirect calls,
                // so they have no use for them.
                if (!structureOnly &&
                    (fc_type == 12 || fc_type == 14 || fc_type == 15 ||
                     fc_type == 17))
                    GUARD_ERROR(
                        "Table.init, table.copy, table.grow and table.fill "
                        "instructions are not allowed.");

                LEB();
                if (fc_type == 12 ||  // table.init
                    fc_type == 14)    // table.copy
                {
                    REQUIRE(1);
                    LEB();
                }
            }
            else if (fc_type == 8)  // memory.init
            {
                LEB();
                REQUIRE(1);
                ADVANCE(1);
            }
            else if (fc_type == 9)  // data.drop
            {
                LEB();
            }
            else if (fc_type == 10)  // memory.copy
            {
                if (!structureOnly &&
                    (rulesVersion & hook_api::GuardRuleFix20250131))
                    GUARD_ERROR("Memory.copy instruction is not allowed.");

                REQUIRE(2);
                ADVANCE(2);
            }
            else if (fc_type == 11)  // memory.fill
            {
                if (!structureOnly &&
                    (rulesVersion & hook_api::GuardRuleFix20250131))
                    GUARD_ERROR("Memory.fill instruction is not allowed.");

                ADVANCE(1);
            }
            else if (fc_type <= 7)  // numeric instructions
            {
                if (rulesVersion & hook_api::GuardRuleNoFloat)
                    GUARD_ERROR(
                        "Floating-point truncation instructions are not "
                        "allowed.");
                // do nothing, these have no parameters
            }
            else
                GUARD_ERROR("Illegal 0xFC instruction");

            continue;
        }

        // memory instructions
        if (instr >= 0x28U && instr <= 0x3EU)  // various loads and stores
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - memory instruction at %d [%x]\n", i, i);

            if ((rulesVersion & hook_api::GuardRuleNoFloat) &&
                (instr == 0x2AU || instr == 0x2BU || instr == 0x38U ||
                 instr == 0x39U))
                GUARD_ERROR(
                    "Floating-point memory instructions are not allowed.");

            REQUIRE(1);
            LEB();
            REQUIRE(1);
            LEB();
            continue;
        }

        // more memory instructions
        if (instr == 0x3FU || instr == 0x40U)
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - memory instruction 2 at %d [%x]\n", i, i);

            REQUIRE(1);

            if (instr == 0x40U && !structureOnly)  // disallow memory.grow
            {
                GUARDLOG(hook::log::MEMORY_GROW)
                    << "GuardCheck "
                    << "Memory.grow instruction not allowed at "
                    << "codesec: " << codesec << " hook byte offset: " << i
                    << "\n";
                return {};
            }

            ADVANCE(1);
            continue;
        }

        // numeric instructions (i32, i64)
        if (instr == 0x41U || instr == 0x42U)  // i32/64.const
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - i.const at %d [%x]\n", i, i);
            REQUIRE(1);
            // these take a signed constant: a negative i64 is ten bytes long
            // and does not fit an unsigned 64 bit read
            SIGNED_LEB();
            continue;
        }

        // more numeric instructions
        if (instr == 0x43U)  // f32.const
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - f32.const at %d [%x]\n", i, i);

            if (rulesVersion & hook_api::GuardRuleNoFloat)
                GUARD_ERROR("Floating-point instructions are not allowed.");

            REQUIRE(4);
            ADVANCE(4);
            continue;
        }

        if (instr == 0x44U)  // f64.const
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - f64.const at %d [%x]\n", i, i);

            if (rulesVersion & hook_api::GuardRuleNoFloat)
                GUARD_ERROR("Floating-point instructions are not allowed.");

            REQUIRE(8);
            ADVANCE(8);
            continue;
        }

        // even more numeric instructions
        if (instr >= 0x45U && instr <= 0xC4U)
        {
            if (DEBUG_GUARD_VERBOSE)
                printf(
                    "Guard checker - numeric instruction at %d [%x]\n", i, i);

            // Reject IEEE-754 float comparisons (0x5B..0x66), float arithmetic
            // (0x8B..0xA6), float-to-int truncations (0xA8..0xAB, 0xAE..0xB1),
            // int-to-float / float conversions (0xB2..0xBB), and float/int
            // bit-reinterpretations (0xBC..0xBF). Pure integer ops including
            // i32.wrap_i64 (0xA7), i64.extend_i32_s/u (0xAC..0xAD), and
            // integer sign-extension ops (0xC0..0xC4) remain allowed.
            if ((rulesVersion & hook_api::GuardRuleNoFloat) &&
                ((instr >= 0x5BU && instr <= 0x66U) ||
                 (instr >= 0x8BU && instr <= 0xA6U) ||
                 (instr >= 0xA8U && instr <= 0xABU) ||
                 (instr >= 0xAEU && instr <= 0xBFU)))
                GUARD_ERROR("Floating-point instructions are not allowed.");

            // these have no arguments
            continue;
        }

        // vector instructions
        if (instr == 0xFDU)
        {
            if (DEBUG_GUARD_VERBOSE)
                printf("Guard checker - vector instruction at %d [%x]\n", i, i);

            if (rulesVersion & hook_api::GuardRuleNoFloat)
                GUARD_ERROR("SIMD vector instructions are not allowed.");

            REQUIRE(1);
            uint64_t v = LEB();

            // No vector instruction is numbered above 0xFF. The VM keeps
            // opcodes in 16 bits, so a larger number can wrap around to an
            // unrelated instruction, e.g. 0x310 to call (0x10), which would
            // then be run without having been checked as one.
            if (v > 0xFFU)
                GUARD_ERROR("Illegal 0xFD instruction");

            // 92 and 93 are v128.load32_zero and v128.load64_zero. They take
            // a memarg like the other loads, and reading on without consuming
            // it leaves the checker parsing immediates as instructions, out
            // of step with what the VM executes.
            if (v <= 11 || v == 92U || v == 93U)  // memargs only
            {
                REQUIRE(1);
                LEB();
                REQUIRE(1);
                LEB();
            }
            else if (v >= 84U && v <= 91U)  // memargs + laneidx (1b)
            {
                REQUIRE(1);
                LEB();
                REQUIRE(1);
                LEB();
                REQUIRE(1);
                ADVANCE(1);
            }
            else if (v >= 21U && v <= 34U)  // laneidx (1b)
            {
                REQUIRE(1);
                ADVANCE(1);
            }
            else if (v == 12U || v == 13U)
            {
                REQUIRE(16);
                ADVANCE(16);
            }
            else
            {
                // no params do nothing
            }
            continue;
        }

        // execution to here is an error, unknown instruction
        {
            char ihex[64];
            ihex[0] = '\0';
            snprintf(
                ihex, 64, "Unknown instruction opcode: %d [%x]", instr, instr);
            GUARD_ERROR(ihex);
        }
    }

    // Leaving the loop any other way means the body ran up to end_offset
    // without the `end` that closes it: either blocks are still open or the
    // last instruction runs across end_offset. The VM would carry on reading,
    // and executing, whatever follows.
    if (!closed)
    {
        GUARDLOG(hook::log::CODE_SIZE_INVALID)
            << "GuardCheck "
            << "Function body does not end where its declared size says it "
               "does "
            << "codesec: " << codesec << " hook byte offset: " << end_offset
            << "\n";
        return {};
    }

    if (structureOnly)
        return 0;

    bool recursion_limit_reached = false;
    auto [instruction_count, execution_cost] =
        compute_wce(&(*root), 0, max_level, &recursion_limit_reached);

    // A loop block is charged its guard once for each iteration it is allowed.
    // The guard call that goes over the bound runs as well, and ends the
    // execution, so there is at most one of those however many loops there
    // are.
    if (has_loop)
        execution_cost +=
            hook_api::loop_head_guard_instructions + hook_api::api_call_cost;
    if (recursion_limit_reached)
    {
        GUARDLOG(hook::log::NESTING_LIMIT)
            << "GuardCheck "
            << "Maximum allowable depth of blocks reached (" << max_level
            << " levels). Flatten "
               "your loops and conditions!.\n";
        return {};
    }

    GUARDLOG(hook::log::INSTRUCTION_COUNT)
        << "GuardCheck "
        << "Total worse-case execution " << (returnCost ? "cost: " : "count: ")
        << (returnCost ? execution_cost : instruction_count) << "\n";

    if (instruction_count >= 0xFFFFU)
    {
        GUARDLOG(hook::log::INSTRUCTION_EXCESS)
            << "GuardCheck "
            << "Maximum possible instructions exceed 65535, please make your "
               "hook smaller "
            << "or check your guards!"
            << "\n";
        return {};
    }
    return returnCost ? execution_cost : instruction_count;
}

// Checks every function body of a code section. `i` is the offset of the
// function count and section_end is one past the last byte of the section,
// which the caller has checked lies inside the module. onFunction is called
// with the index and worst case instruction count (or cost, with returnCost)
// of each function that passes. Returns false if the section is invalid. May
// throw overflow_error, length_error.
//
// The VM reads the bodies back to back, taking each one to end at the `end`
// that closes it and ignoring the size it declares. The bodies are therefore
// required to fill the section exactly, each one ending where it says it
// does, so that no byte of the section is skipped over here and run there.
inline bool
check_code_section(
    std::vector<uint8_t> const& wasm,
    int i,
    int section_end,
    int guard_func_idx,
    int last_import_idx,
    GuardLog guardLog,
    std::string guardLogAccStr,
    bool returnCost,
    uint64_t rulesVersion,
    bool structureOnly,
    std::function<void(int, uint64_t)> const& onFunction)
{
#define CODE_SECTION_ERROR(msg)                                        \
    {                                                                  \
        GUARDLOG(hook::log::CODE_SIZE_INVALID)                         \
            << "Malformed transaction. " << (msg) << " Codesec: " << j \
            << " Offset: " << i << "\n";                               \
        return {};                                                     \
    }

    uint64_t j = 0;

    if (i >= section_end)
        CODE_SECTION_ERROR("Hook code section is empty.");

    // RH TODO: parse anywhere else an expr is allowed in wasm and
    // enforce rules there too these are the functions
    uint64_t const func_count = LEB();
    if (i > section_end || func_count > static_cast<uint64_t>(section_end - i))
        CODE_SECTION_ERROR(
            "Hook function body count exceeds the remaining bytes of the code "
            "section.");

    for (; j < func_count; ++j)
    {
        if (i >= section_end)
            CODE_SECTION_ERROR(
                "Hook code section ends before the last of its functions.");

        uint64_t const code_size = LEB();
        if (i > section_end ||
            code_size > static_cast<uint64_t>(section_end - i))
            CODE_SECTION_ERROR(
                "Hook function body size is invalid: it runs past the end of "
                "the code section.");

        int const code_end = i + static_cast<int>(code_size);

        // parse locals
        if (i >= code_end)
            CODE_SECTION_ERROR("Function body is empty.");

        uint64_t const local_groups = LEB();
        if (i > code_end || local_groups > static_cast<uint64_t>(code_end - i))
            CODE_SECTION_ERROR("Hook local declarations exceed function body.");

        uint64_t local_count = 0;
        for (uint64_t k = 0; k < local_groups; ++k)
        {
            if (i >= code_end)
                CODE_SECTION_ERROR(
                    "Function locals run past the declared size of the body.");

            uint64_t const group_size = LEB();

            if (i >= code_end)
                CODE_SECTION_ERROR(
                    "Function locals run past the declared size of the body.");

            // The VM allocates every local each time the function is entered,
            // whether or not it is used, at no cost to the hook.
            if (group_size > hook_api::max_function_locals - local_count)
            {
                GUARDLOG(hook::log::LOCALS_EXCESS)
                    << "Malformed transaction. "
                    << "Hook function declares more than "
                    << hook_api::max_function_locals << " locals. "
                    << "Codesec: " << j << "\n";
                return {};
            }
            local_count += group_size;

            bool const floatDisallowed =
                (rulesVersion & hook_api::GuardRuleNoFloat) != 0;
            bool const validLocal = floatDisallowed
                ? (wasm[i] == 0x7EU || wasm[i] == 0x7FU)
                : (wasm[i] >= 0x7CU && wasm[i] <= 0x7FU);
            if (!validLocal)
            {
                GUARDLOG(hook::log::TYPE_INVALID) << "Invalid local type. "
                                                  << "Codesec: " << j << " "
                                                  << "Local: " << k << " "
                                                  << "Offset: " << i << "\n";
                return {};
            }
            i++;
        }

        // a body always has at least the `end` that closes it
        if (i >= code_end)
            CODE_SECTION_ERROR(
                "Hook truncated or otherwise invalid. Function body has no "
                "instructions.");

        // execution to here means we are up to the actual expr for the
        // codesec/function

        auto valid = check_guard(
            wasm,
            static_cast<int>(j),
            i,
            code_end,
            guard_func_idx,
            last_import_idx,
            guardLog,
            guardLogAccStr,
            returnCost,
            rulesVersion,
            structureOnly);

        if (!valid)
            return {};

        onFunction(static_cast<int>(j), *valid);

        // check_guard only passes a body that ends exactly here
        i = code_end;
    }

    if (i != section_end)
        CODE_SECTION_ERROR(
            "Hook code section continues after the last of its functions.");

    return true;

#undef CODE_SECTION_ERROR
}

// Checks that an installed hook's code section is laid out the way the guard
// checker requires: every function body ends where its declared size says it
// does, the bodies fill the section, and no function declares more than
// max_function_locals locals. None of the other rules are applied, so that a
// hook set under an earlier version of the rules is not affected.
//
// This is run before a hook is executed. validateGuards did not enforce any
// of this in the past, which let a hook hide instructions from every one of
// its rules by understating the size of a function. Returns false if the hook
// must not be run. May throw overflow_error, length_error.
inline bool
validateCodeStructure(std::vector<uint8_t> const& wasm)
{
    GuardLog guardLog;
    std::string guardLogAccStr;

    for (int i = 8; i < wasm.size();)
    {
        int const section_type = wasm[i++];
        if (i >= wasm.size())
            return false;

        uint64_t const section_bytes = LEB();
        if (section_bytes > wasm.size() - i)
            return false;

        int const next_section = i + static_cast<int>(section_bytes);

        if (section_type == 10 &&
            !check_code_section(
                wasm,
                i,
                next_section,
                -1,
                -1,
                guardLog,
                guardLogAccStr,
                false,
                0,
                true,
                [](int, uint64_t) {}))
            return false;

        i = next_section;
    }

    return true;
}

// RH TODO: reprogram this function to use REQUIRE/ADVANCE
// may throw overflow_error
inline std::optional<  // unpopulated means invalid
    std::pair<
        uint64_t,  // max instruction count for hook()
        uint64_t   // max instruction count for cbak()
        >>
validateGuards(
    std::vector<uint8_t> const& wasm,
    GuardLog guardLog,
    std::string guardLogAccStr,
    bool returnCost,
    hook_api::APIWhitelist const import_whitelist,
    /* RH NOTE:
     * rules version is a bit field, so rule update 1 is 0x01, update 2 is 0x02
     * and update 3 is 0x04 ideally at rule version 3 all bits so far are set
     * (0b111) so the ruleVersion = 7, however if a specific rule update must be
     * rolled back due to unforeseen behaviour then this may no longer be the
     * case. using a bit field here leaves us flexible to rollback changes that
     * might have unforeseen consequences, without also rolling back further
     * changes that are fine.
     */
    uint64_t rulesVersion = 0x00)
{
    uint64_t byteCount = wasm.size();

    // 63 bytes is the smallest possible valid hook wasm
    if (byteCount < 63U)
    {
        GUARDLOG(hook::log::WASM_TOO_SMALL)
            << "Malformed transaction: Hook was not valid webassembly binary. "
               "Too small."
            << "\n";
        return {};
    }

    // check header, magic number
    unsigned char header[8] = {
        0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U};
    for (int i = 0; i < 8; ++i)
    {
        if (wasm[i] != header[i])
        {
            GUARDLOG(hook::log::WASM_BAD_MAGIC)
                << "Malformed transaction: Hook was not valid webassembly "
                   "binary. "
                << "Missing magic number or version."
                << "\n";
            return {};
        }
    }

    // these will store the function type indicies of hook and cbak if
    // hook and cbak are found in the export section
    std::optional<uint64_t> hook_func_idx;
    std::optional<uint64_t> cbak_func_idx;

    // this maps function ids to type ids, used for looking up the type of cbak
    // and hook as established inside the wasm binary.
    std::map<uint64_t, uint64_t> func_type_map;
    // used to check that every import sharing a type has the same signature
    std::map<
        uint64_t /* type idx */,
        std::map<int /* import index */, std::string /* api name */>>
        import_type_map;

    // now we check for guards... first check if _g is imported
    int guard_import_number = -1;
    int last_import_number = -1;
    uint64_t import_count = 0;
    int last_section_type = 0;
    bool has_memory = false;  // a memory of at least one page was declared
    for (std::size_t i = 8, j = 0; i < wasm.size();)
    {
        if (i <= j)
        {
            // if the loop does not make strict forward progress then
            // it's an infinite loop edge case
            GUARDLOG(hook::log::WASM_PARSE_LOOP)
                << "Malformed transaction: Hook is invalid WASM binary."
                << "\n";
            return {};
        }

        j = i;

        // each web assembly section begins with a single byte section type
        // followed by an leb128 length
        int section_type = wasm[i++];

        if (section_type == 0)
        {
            GUARDLOG(hook::log::CUSTOM_SECTION_DISALLOWED)
                << "Malformed transaction. "
                << "Hook contained a custom section, which is not allowed. Use "
                   "cleaner.\n";
            return {};
        }

        if (section_type <= last_section_type)
        {
            GUARDLOG(hook::log::SECTIONS_OUT_OF_SEQUENCE)
                << "Malformed transcation. "
                << "Hook contained wasm sections that were either repeated or "
                   "were out of sequence.\n";
            return {};
        }

        last_section_type = section_type;

        uint64_t const section_length = parseLeb128(wasm, i, &i);
        CHECK_SHORT_HOOK();

        // The section must lie inside the module. The second pass relies on
        // this too: it walks the same sections.
        if (section_length > wasm.size() - i)
        {
            GUARDLOG(hook::log::SHORT_HOOK)
                << "Malformed transaction: Hook section length exceeds binary "
                   "size.\n";
            return {};
        }

        if (DEBUG_GUARD_VERBOSE)
            printf(
                "WASM binary analysis -- upto %zu: section %d with length "
                "%llu\n",
                i,
                section_type,
                static_cast<unsigned long long>(section_length));

        std::size_t const next_section =
            i + static_cast<std::size_t>(section_length);

        if (section_type == 2)  // import section
        {
            // we are interested in the import section... we need to know if _g
            // is imported and which import# it is
            import_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            if (import_count == 0)
            {
                GUARDLOG(hook::log::IMPORTS_MISSING)
                    << "Malformed transaction. "
                    << "Hook did not import any functions... "
                    << "required at least guard(uint32_t, uint32_t) and accept "
                       "or rollback"
                    << "\n";
                return {};
            }
            if (import_count > wasm.size() - i)
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook import count exceeds "
                       "remaining bytes.\n";
                return {};
            }

            // process each import one by one
            int func_upto = 0;  // not all imports are functions so we need an
                                // indep counter for these
            for (uint64_t imp = 0; imp < import_count; ++imp)
            {
                // first check module name
                uint64_t const mod_length = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (mod_length < 1 || mod_length > (wasm.size() - i))
                {
                    GUARDLOG(hook::log::IMPORT_MODULE_BAD)
                        << "Malformed transaction. "
                        << "Hook attempted to specify nil or invalid import "
                           "module"
                        << "\n";
                    return {};
                }

                if (std::string_view(
                        (const char*)(wasm.data() + i),
                        static_cast<std::size_t>(mod_length)) != "env")
                {
                    GUARDLOG(hook::log::IMPORT_MODULE_ENV)
                        << "Malformed transaction. "
                        << "Hook attempted to specify import module other than "
                           "'env'"
                        << "\n";
                    return {};
                }

                i += static_cast<std::size_t>(mod_length);
                CHECK_SHORT_HOOK();

                // next get import name
                uint64_t const name_length = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (name_length < 1 || name_length > (wasm.size() - i))
                {
                    GUARDLOG(hook::log::IMPORT_NAME_BAD)
                        << "Malformed transaction. "
                        << "Hook attempted to specify nil or invalid import "
                           "name"
                        << "\n";
                    return {};
                }

                std::string import_name{
                    (const char*)(wasm.data() + i),
                    static_cast<std::size_t>(name_length)};

                i += static_cast<std::size_t>(name_length);
                CHECK_SHORT_HOOK();

                // next get import type
                if (wasm[i] > 0x00)
                {
                    // not a function import
                    GUARDLOG(hook::log::IMPORT_ILLEGAL)
                        << "Malformed transaction. "
                        << "Hook attempted to import an import type other than "
                           "a function.\n";
                    return {};
                }

                // execution to here means it's a function import
                i++;
                CHECK_SHORT_HOOK();
                uint64_t const type_idx = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();

                auto it = import_whitelist.find(import_name);
                auto it_end = import_whitelist.end();
                bool found_in_whitelist = (it != it_end);

                if (import_name == "_g")
                    guard_import_number = func_upto;

                if (!found_in_whitelist)
                {
                    GUARDLOG(hook::log::IMPORT_ILLEGAL)
                        << "Malformed transaction. "
                        << "Hook attempted to import a function that does "
                           "not "
                        << "appear in the hook_api function set: `"
                        << import_name << "`"
                        << "\n";
                    return {};
                }

                // add to import map
                import_type_map[type_idx].emplace(
                    func_upto, std::move(import_name));

                func_upto++;
            }

            if (guard_import_number == -1)
            {
                GUARDLOG(hook::log::GUARD_IMPORT)
                    << "Malformed transaction. "
                    << "Hook did not import _g (guard) function"
                    << "\n";
                return {};
            }

            last_import_number = func_upto - 1;

            // we have an imported guard function, so now we need to enforce the
            // guard rule: all loops must start with a guard call before any
            // branching to enforce these rules we must do a second pass of the
            // wasm in case the function section was placed in this wasm binary
            // before the import section
        }
        else if (section_type == 7)  // export section
        {
            uint64_t const export_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            if (export_count == 0)
            {
                GUARDLOG(hook::log::EXPORTS_MISSING)
                    << "Malformed transaction. "
                    << "Hook did not export any functions... "
                    << "required hook(int64_t), callback(int64_t)."
                    << "\n";
                return {};
            }
            if (export_count > wasm.size() - i)
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook export count exceeds "
                       "remaining bytes.\n";
                return {};
            }

            for (uint64_t exp_idx = 0; exp_idx < export_count; ++exp_idx)
            {
                uint64_t const name_len = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (name_len > wasm.size() - i)
                {
                    GUARDLOG(hook::log::SHORT_HOOK)
                        << "Malformed transaction: Hook export name exceeds "
                           "remaining bytes.\n";
                    return {};
                }
                // the check above means all four bytes are in bounds here
                if (name_len == 4)
                {
                    if (wasm[i] == 'h' && wasm[i + 1] == 'o' &&
                        wasm[i + 2] == 'o' && wasm[i + 3] == 'k')
                    {
                        i += static_cast<std::size_t>(name_len);
                        CHECK_SHORT_HOOK();
                        if (wasm[i] != 0)
                        {
                            GUARDLOG(hook::log::EXPORT_HOOK_FUNC)
                                << "Malformed transaction. "
                                << "Hook did not export: A valid int64_t "
                                   "hook(uint32_t)"
                                << "\n";
                            return {};
                        }

                        i++;
                        CHECK_SHORT_HOOK();
                        hook_func_idx = parseLeb128(wasm, i, &i);
                        CHECK_SHORT_HOOK();
                        continue;
                    }

                    if (wasm[i] == 'c' && wasm[i + 1] == 'b' &&
                        wasm[i + 2] == 'a' && wasm[i + 3] == 'k')
                    {
                        i += static_cast<std::size_t>(name_len);
                        CHECK_SHORT_HOOK();
                        if (wasm[i] != 0)
                        {
                            GUARDLOG(hook::log::EXPORT_CBAK_FUNC)
                                << "Malformed transaction. "
                                << "Hook did not export: A valid int64_t "
                                   "cbak(uint32_t)"
                                << "\n";
                            return {};
                        }
                        i++;
                        CHECK_SHORT_HOOK();
                        cbak_func_idx = parseLeb128(wasm, i, &i);
                        CHECK_SHORT_HOOK();
                        continue;
                    }
                }

                i += static_cast<std::size_t>(name_len);
                CHECK_SHORT_HOOK();
                i++;  // export kind
                CHECK_SHORT_HOOK();
                parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
            }

            // execution to here means export section was parsed
            if (!hook_func_idx)
            {
                GUARDLOG(hook::log::EXPORT_MISSING)
                    << "Malformed transaction. "
                    << "Hook did not export: "
                    << (!hook_func_idx ? "int64_t hook(uint32_t); " : "")
                    << "\n";
                return {};
            }
        }
        else if (section_type == 3)  // function section
        {
            uint64_t const function_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            if (function_count == 0)
            {
                GUARDLOG(hook::log::FUNCS_MISSING)
                    << "Malformed transaction. "
                    << "Hook did not establish any functions... "
                    << "required hook(int64_t), callback(int64_t)."
                    << "\n";
                return {};
            }
            if (function_count > wasm.size() - i)
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook function count exceeds "
                       "remaining bytes.\n";
                return {};
            }

            for (uint64_t fn = 0; fn < function_count; ++fn)
            {
                uint64_t const type_idx = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (DEBUG_GUARD)
                    printf(
                        "Function map: func %llu -> type %llu\n",
                        static_cast<unsigned long long>(fn),
                        static_cast<unsigned long long>(type_idx));
                func_type_map[fn] = type_idx;
            }
        }
        else if (section_type == 4)  // table section
        {
            // Tables are allocated in full each time the hook is
            // instantiated, at no cost to the hook, so bound what a hook may
            // ask for.
            uint64_t const table_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            uint64_t table_elements = 0;
            for (uint64_t t = 0; t < table_count; ++t)
            {
                i++;  // reference type
                CHECK_SHORT_HOOK();
                uint8_t const limits_type = wasm[i++];
                CHECK_SHORT_HOOK();
                if (limits_type > 0x01U)
                {
                    GUARDLOG(hook::log::LIMITS_INVALID)
                        << "Malformed transaction. "
                        << "Hook declared a table with an unsupported limits "
                           "type.\n";
                    return {};
                }
                uint64_t const table_min = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (limits_type == 0x01U)
                {
                    parseLeb128(wasm, i, &i);  // maximum
                    CHECK_SHORT_HOOK();
                }
                if (table_min > hook_api::max_table_elements ||
                    table_elements + table_min > hook_api::max_table_elements)
                {
                    GUARDLOG(hook::log::TABLE_EXCESS)
                        << "Malformed transaction. "
                        << "Hook declared tables with more than "
                        << hook_api::max_table_elements
                        << " elements in total.\n";
                    return {};
                }
                table_elements += table_min;
            }
        }
        else if (section_type == 5)  // memory section
        {
            // memory.grow is not allowed, so the declared minimum is all the
            // memory the hook will ever have.
            uint64_t const memory_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            if (memory_count > 1)
            {
                GUARDLOG(hook::log::MEMORY_EXCESS)
                    << "Malformed transaction. "
                    << "Hook declared more than one memory.\n";
                return {};
            }
            for (uint64_t m = 0; m < memory_count; ++m)
            {
                uint8_t const limits_type = wasm[i++];
                CHECK_SHORT_HOOK();
                if (limits_type > 0x01U)
                {
                    GUARDLOG(hook::log::LIMITS_INVALID)
                        << "Malformed transaction. "
                        << "Hook declared a memory with an unsupported limits "
                           "type.\n";
                    return {};
                }
                uint64_t const memory_min = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (limits_type == 0x01U)
                {
                    parseLeb128(wasm, i, &i);  // maximum
                    CHECK_SHORT_HOOK();
                }
                if (memory_min > hook_api::max_memory_pages)
                {
                    GUARDLOG(hook::log::MEMORY_EXCESS)
                        << "Malformed transaction. "
                        << "Hook declared a memory of more than "
                        << hook_api::max_memory_pages << " pages.\n";
                    return {};
                }
                if (memory_min >= 1)
                    has_memory = true;
            }
        }
        else if (
            section_type == 6 &&
            (rulesVersion & hook_api::GuardRuleNoFloat))  // global section
        {
            uint64_t const global_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            for (uint64_t g = 0; g < global_count; ++g)
            {
                uint8_t const val_type = wasm[i++];
                CHECK_SHORT_HOOK();
                if (val_type == 0x7DU || val_type == 0x7CU || val_type == 0x7BU)
                {
                    GUARDLOG(hook::log::TYPE_INVALID)
                        << "Invalid global type (floating-point and SIMD "
                           "globals are not allowed). "
                        << "Global: " << g << " Offset: " << i << "\n";
                    return {};
                }
                i++;  // mutability byte
                CHECK_SHORT_HOOK();
                // Parse constant init expression until 0x0B (end)
                while (i < wasm.size() && wasm[i] != 0x0BU)
                {
                    uint8_t const init_op = wasm[i++];
                    CHECK_SHORT_HOOK();
                    if (init_op == 0x41U || init_op == 0x42U)
                    {
                        parseSignedLeb128(wasm, i, &i);
                        CHECK_SHORT_HOOK();
                    }
                    else if (init_op == 0x23U || init_op == 0xD2U)
                    {
                        parseLeb128(wasm, i, &i);
                        CHECK_SHORT_HOOK();
                    }
                    else if (init_op == 0xD0U)
                    {
                        i++;
                        CHECK_SHORT_HOOK();
                    }
                    else
                    {
                        GUARDLOG(hook::log::TYPE_INVALID)
                            << "Invalid global initializer opcode. "
                            << "Global: " << g << " Offset: " << i << "\n";
                        return {};
                    }
                }
                CHECK_SHORT_HOOK();
                i++;  // consume 0x0B end
                CHECK_SHORT_HOOK();
            }
        }

        i = next_section;
        continue;
    }

    // the import section is optional in the wasm grammar, so its absence must
    // be rejected here rather than only inside the import section branch
    if (guard_import_number == -1)
    {
        GUARDLOG(hook::log::GUARD_IMPORT)
            << "Malformed transaction. "
            << "Hook did not import _g (guard) function"
            << "\n";
        return {};
    }

    // _g and the other hook APIs fail without a memory to read from, so a hook
    // with none (or an empty one) is never counted or stopped by its guards
    if (!has_memory)
    {
        GUARDLOG(hook::log::MEMORY_MISSING)
            << "Malformed transaction. "
            << "Hook did not declare a memory of at least one page"
            << "\n";
        return {};
    }

    if (!hook_func_idx)
    {
        GUARDLOG(hook::log::EXPORT_MISSING)
            << "Malformed transaction. "
            << "Hook did not export: int64_t hook(uint32_t); "
            << "\n";
        return {};
    }

    // we must subtract import_count from the hook and cbak function in order to
    // be able to look them up in the functions section. this is a rule of the
    // webassembly spec note that at this point in execution we are guarenteed
    // these are populated
    if (*hook_func_idx < import_count ||
        (cbak_func_idx && *cbak_func_idx < import_count))
    {
        GUARDLOG(hook::log::FUNC_TYPELESS)
            << "Malformed transaction. "
            << "hook or cbak functions did not have a corresponding type in "
               "WASM binary."
            << "\n";
        return {};
    }

    *hook_func_idx -= import_count;

    if (cbak_func_idx)
        *cbak_func_idx -= import_count;

    if (func_type_map.find(*hook_func_idx) == func_type_map.end() ||
        (cbak_func_idx &&
         func_type_map.find(*cbak_func_idx) == func_type_map.end()))
    {
        GUARDLOG(hook::log::FUNC_TYPELESS)
            << "Malformed transaction. "
            << "hook or cbak functions did not have a corresponding type in "
               "WASM binary."
            << "\n";
        return {};
    }

    uint64_t const hook_type_idx = func_type_map[*hook_func_idx];

    // cbak function is optional so if it exists it has a type otherwise it is
    // skipped in checks
    if (cbak_func_idx && func_type_map[*cbak_func_idx] != hook_type_idx)
    {
        GUARDLOG(hook::log::HOOK_CBAK_DIFF_TYPES)
            << "Malformed transaction. "
            << "Hook and cbak func must have the same type. int64_t "
               "(*)(uint32_t).\n";
        return {};
    }

    int64_t maxInstrCountHook = 0;
    int64_t maxInstrCountCbak = 0;

    // second pass... where we check all the guard function calls follow the
    // guard rules minimal other validation in this pass because first pass
    // caught most of it
    for (std::size_t i = 8, prev_i = 0; i < wasm.size();)
    {
        if (i <= prev_i)
        {
            GUARDLOG(hook::log::WASM_PARSE_LOOP)
                << "Malformed transaction: Hook is invalid WASM binary.\n";
            return {};
        }
        prev_i = i;

        int section_type = wasm[i++];
        uint64_t const section_length = parseLeb128(wasm, i, &i);
        CHECK_SHORT_HOOK();
        if (section_length > wasm.size() - i)
        {
            GUARDLOG(hook::log::SHORT_HOOK)
                << "Malformed transaction: Hook section length exceeds binary "
                   "size.\n";
            return {};
        }
        std::size_t const next_section =
            i + static_cast<std::size_t>(section_length);

        if (section_type == 1)  // type section
        {
            uint64_t const type_count = parseLeb128(wasm, i, &i);
            CHECK_SHORT_HOOK();
            if (type_count > wasm.size() - i)
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook type count exceeds "
                       "remaining bytes.\n";
                return {};
            }
            for (uint64_t j = 0; j < type_count; ++j)
            {
                if (wasm[i++] != 0x60)
                {
                    GUARDLOG(hook::log::FUNC_TYPE_INVALID)
                        << "Invalid function type. "
                        << "Codesec: " << section_type << " "
                        << "Local: " << j << " "
                        << "Offset: " << i << "\n";
                    return {};
                }
                CHECK_SHORT_HOOK();

                // check the consistency of the type
                std::optional<std::string> first_name;
                std::optional<
                    std::reference_wrapper<std::vector<uint8_t> const>>
                    first_signature;
                if (auto const& usage = import_type_map.find(j);
                    usage != import_type_map.end())
                {
                    for (auto const& [import_idx, api_name] : usage->second)
                    {
                        auto const& api_signature =
                            import_whitelist.find(api_name)->second;

                        if (!first_signature)
                        {
                            first_name = api_name;
                            first_signature = api_signature;
                            continue;
                        }

                        if (api_signature != (*first_signature).get())
                        {
                            GUARDLOG(hook::log::FUNC_TYPE_INVALID)
                                << "Function type is inconsitent across "
                                   "referenced apis. "
                                << "This probably means one of your apis has "
                                   "the wrong signature. "
                                << "(Either: " << *first_name
                                << ", or: " << api_name << ".) "
                                << "Codesec: " << section_type << " "
                                << "Local: " << j << " "
                                << "Offset: " << i << "\n";
                            return {};
                        }
                    }
                }
                else if (j == hook_type_idx)
                {
                    // pass
                }
                else
                {
                    // fail
                    GUARDLOG(hook::log::FUNC_TYPE_INVALID)
                        << "Invalid function type. Not used by any import or "
                           "hook/cbak func. "
                        << "Codesec: " << section_type << " "
                        << "Local: " << j << " "
                        << "Offset: " << i << "\n";
                    return {};
                }

                uint64_t const param_count = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();
                if (j == hook_type_idx)
                {
                    if (param_count != 1)
                    {
                        GUARDLOG(hook::log::PARAM_HOOK_CBAK)
                            << "Malformed transaction. "
                            << "hook and cbak function definition must have "
                               "exactly one parameter (uint32_t)."
                            << "\n";
                        return {};
                    }
                }
                else if (param_count != (*first_signature).get().size() - 1)
                {
                    GUARDLOG(hook::log::FUNC_TYPE_INVALID)
                        << "Malformed transaction. "
                        << "Hook API: " << *first_name
                        << " has the wrong number of parameters.\n";
                    return {};
                }

                for (uint64_t k = 0; k < param_count; ++k)
                {
                    uint64_t const param_type = parseLeb128(wasm, i, &i);
                    CHECK_SHORT_HOOK();
                    bool const floatDisallowed =
                        (rulesVersion & hook_api::GuardRuleNoFloat) != 0;
                    if (param_type == 0x7FU || param_type == 0x7EU ||
                        (!floatDisallowed &&
                         (param_type == 0x7DU || param_type == 0x7CU)))
                    {
                        // pass, this is fine
                    }
                    else
                    {
                        GUARDLOG(hook::log::FUNC_PARAM_INVALID)
                            << "Invalid parameter type in function type. "
                            << "Codesec: " << section_type << " "
                            << "Local: " << j << " "
                            << "Offset: " << i << "\n";
                        return {};
                    }

                    if (DEBUG_GUARD)
                        printf(
                            "Function type idx: %llu, hook_func_idx: %llu, "
                            "cbak_func_idx: %lld "
                            "param_count: %llu param_type: %llx\n",
                            static_cast<unsigned long long>(j),
                            static_cast<unsigned long long>(*hook_func_idx),
                            static_cast<long long>(
                                cbak_func_idx
                                    ? static_cast<int64_t>(*cbak_func_idx)
                                    : -1),
                            static_cast<unsigned long long>(param_count),
                            static_cast<unsigned long long>(param_type));

                    // hook and cbak parameter check here
                    if (j == hook_type_idx)
                    {
                        if (param_type != 0x7FU /* i32 */)
                        {
                            GUARDLOG(hook::log::PARAM_HOOK_CBAK)
                                << "Malformed transaction. "
                                << "hook and cbak function definition must "
                                   "have exactly one uint32_t parameter."
                                << "\n";
                            return {};
                        }
                    }
                    else if ((*first_signature).get()[k + 1] != param_type)
                    {
                        GUARDLOG(hook::log::FUNC_PARAM_INVALID)
                            << "Malformed transaction. "
                            << "Hook API: " << *first_name
                            << " definition parameters incorrect."
                            << "\n";
                        return {};
                    }
                }

                uint64_t const result_count = parseLeb128(wasm, i, &i);
                CHECK_SHORT_HOOK();

                // this needs a reliable hook cleaner otherwise it will catch
                // most compilers out
                if (result_count != 1)
                {
                    GUARDLOG(hook::log::FUNC_RETURN_COUNT)
                        << "Malformed transaction. "
                        << "Hook declares a function type that returns fewer "
                           "or more than one value. "
                        << "\n";
                    return {};
                }

                // this can only ever be 1 in production, but in testing it may
                // also be 0 or >1 so for completeness this loop is here but can
                // be taken out in prod
                for (uint64_t k = 0; k < result_count; ++k)
                {
                    uint64_t const result_type = parseLeb128(wasm, i, &i);
                    CHECK_SHORT_HOOK();
                    bool const floatDisallowed =
                        (rulesVersion & hook_api::GuardRuleNoFloat) != 0;
                    if (result_type == 0x7F || result_type == 0x7E ||
                        (!floatDisallowed &&
                         (result_type == 0x7D || result_type == 0x7C)))
                    {
                        // pass, this is fine
                    }
                    else
                    {
                        GUARDLOG(hook::log::FUNC_RETURN_INVALID)
                            << "Invalid return type in function type. "
                            << "Codesec: " << section_type << " "
                            << "Local: " << j << " "
                            << "Offset: " << i << "\n";
                        return {};
                    }

                    if (DEBUG_GUARD)
                        printf(
                            "Function type idx: %llu, hook_func_idx: %llu, "
                            "cbak_func_idx: %lld "
                            "result_count: %llu result_type: %llx\n",
                            static_cast<unsigned long long>(j),
                            static_cast<unsigned long long>(*hook_func_idx),
                            static_cast<long long>(
                                cbak_func_idx
                                    ? static_cast<int64_t>(*cbak_func_idx)
                                    : -1),
                            static_cast<unsigned long long>(result_count),
                            static_cast<unsigned long long>(result_type));

                    // hook and cbak return type check here
                    if (j == hook_type_idx)
                    {
                        if (result_count != 1 || result_type != 0x7E /* i64 */)
                        {
                            GUARDLOG(hook::log::RETURN_HOOK_CBAK)
                                << "Malformed transaction. "
                                << (j == hook_type_idx ? "hook" : "cbak")
                                << " j=" << j << " "
                                << " function definition must have exactly one "
                                   "int64_t return type. "
                                << "resultcount=" << result_count
                                << ", resulttype=" << result_type << ", "
                                << "paramcount=" << param_count << "\n";
                            return {};
                        }
                    }
                    else if ((*first_signature).get()[0] != result_type)
                    {
                        GUARDLOG(hook::log::FUNC_RETURN_INVALID)
                            << "Malformed transaction. "
                            << "Hook API: " << *first_name
                            << " definition return type incorrect."
                            << "\n";
                        return {};
                    }
                }
            }
        }
        else if (section_type == 10)  // code section
        {
            // check_code_section works in int offsets
            if (next_section >
                static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                GUARDLOG(hook::log::SHORT_HOOK)
                    << "Malformed transaction: Hook code section exceeds "
                       "maximum supported offset.\n";
                return {};
            }

            if (!check_code_section(
                    wasm,
                    static_cast<int>(i),
                    static_cast<int>(next_section),
                    guard_import_number,
                    last_import_number,
                    guardLog,
                    guardLogAccStr,
                    returnCost,
                    rulesVersion,
                    false,
                    [&](int j, uint64_t wce) {
                        if (hook_func_idx && *hook_func_idx == j)
                            maxInstrCountHook = wce;
                        else if (cbak_func_idx && *cbak_func_idx == j)
                            maxInstrCountCbak = wce;
                    }))
                return {};
        }
        i = next_section;
    }

    // execution to here means guards are installed correctly

    return std::pair<uint64_t, uint64_t>{maxInstrCountHook, maxInstrCountCbak};
}

#endif
