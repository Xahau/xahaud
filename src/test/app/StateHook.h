// Test hook that writes or erases 256 state entries of 4096 bytes; erasing them
// makes about 1.08 MB of transaction metadata, more than a ledger can store.
// Shared by MetaSizeLimit_test.cpp and HookEmitTxn_test.cpp.
#ifndef RIPPLE_TEST_APP_STATEHOOK_H_INCLUDED
#define RIPPLE_TEST_APP_STATEHOOK_H_INCLUDED

#include <test/jtx.h>
#include <test/jtx/hook.h>

#include <xrpl/hook/Misc.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

// Hand-assembled hook: `hook` writes (or, with `erase`, deletes) state
// entries of 4096 bytes with keys first .. first + count - 1. Both record
// the data in metadata: 256 entries make about 1.08 MB.
inline Blob
stateWasm(bool erase, int first, int count)
{
    auto sleb = [](int v) {
        Blob out;
        for (;;)
        {
            std::uint8_t b = v & 0x7f;
            v >>= 7;
            if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40)))
            {
                out.push_back(b);
                return out;
            }
            out.push_back(b | 0x80);
        }
    };
    Blob w{0x00, 'a', 's', 'm', 1, 0, 0, 0};
    auto section = [&](std::uint8_t sid, Blob const& body) {
        w.push_back(sid);
        w.push_back(body.size());  // all bodies are shorter than 128
        w.insert(w.end(), body.begin(), body.end());
    };
    // _g (i32,i32)->i32; state_set (4 x i32)->i64; accept
    // (i32,i32,i64)->i64; hook (i32)->i64
    section(1, {4,    0x60, 2,    0x7f, 0x7f, 1,    0x7f, 0x60, 4,
                0x7f, 0x7f, 0x7f, 0x7f, 1,    0x7e, 0x60, 3,    0x7f,
                0x7f, 0x7e, 1,    0x7e, 0x60, 1,    0x7f, 1,    0x7e});
    section(2, {3,   3,   'e', 'n', 'v', 2,   '_', 'g', 0,   0,   3,   'e', 'n',
                'v', 9,   's', 't', 'a', 't', 'e', '_', 's', 'e', 't', 0,   1,
                3,   'e', 'n', 'v', 6,   'a', 'c', 'c', 'e', 'p', 't', 0,   2});
    section(3, {1, 3});
    section(5, {1, 0, 1});
    section(7, {1, 4, 'h', 'o', 'o', 'k', 0, 3});

    // one i32 local i = first; loop { _g(2, 256); mem[4096] = i;
    // state_set(0, len, 4096, 32); i += 1; br_if i < first + count };
    // accept(0, 0, 0)
    Blob body{1, 1, 0x7f};
    auto add = [&](Blob const& b) {
        body.insert(body.end(), b.begin(), b.end());
    };
    add({0x41});
    add(sleb(first));
    add({0x21, 0,    0x03, 0x40, 0x41, 2,    0x41, 0x80, 2,    0x10, 0,   0x1a,
         0x41, 0x80, 0x20, 0x20, 0,    0x36, 2,    0,    0x41, 0,    0x41});
    add(erase ? Blob{0x00} : Blob{0x80, 0x20});
    add(
        {0x41,
         0x80,
         0x20,
         0x41,
         0x20,
         0x10,
         1,
         0x1a,
         0x20,
         0,
         0x41,
         1,
         0x6a,
         0x22,
         0,
         0x41});
    add(sleb(first + count));
    add({0x49, 0x0d, 0, 0x0b, 0x41, 0, 0x41, 0, 0x42, 0, 0x10, 2, 0x0b});
    Blob code{1, static_cast<std::uint8_t>(body.size())};
    code.insert(code.end(), body.begin(), body.end());
    section(10, code);
    return w;
}

// Put 256 state entries of 4096 bytes on `acct` (HookStateScale 16) with a
// hook that fires on Invoke, then replace it with the eraser hook firing
// only on transaction type `tt`, weakly if `weak`.
inline bool
installStateHook(jtx::Env& env, jtx::Account const& acct, TxType tt, bool weak)
{
    using namespace jtx;
    Json::Value jv = noop(acct);
    jv[sfHookStateScale.fieldName] = 16;
    env(jv, fee(XRP(10)));
    if (weak)
        env(fset(acct, asfTshCollect));
    auto const set = [&](bool erase, int first, int count, TxType fire) {
        auto h = hso(strHex(stateWasm(erase, first, count)));
        // active low, except ttHOOK_SET which is active high and kept
        // clear
        h[jss::HookOn] =
            to_string(~(UINT256_BIT[fire] | UINT256_BIT[ttHOOK_SET]));
        h[jss::Flags] = hsfOVERRIDE | (erase && weak ? hsfCOLLECT : 0);
        env(hook(acct, {{h}}, 0), fee(XRP(10)));
        env.close();
    };
    // 128 entries per Invoke: 256 at once would itself be oversize
    for (int first : {0, 128})
    {
        set(false, first, 128, ttINVOKE);
        env(invoke::invoke(acct), fee(XRP(100)));
        env.close();
    }
    bool const filled = env.closed()
                            ->read(keylet::account(acct))
                            ->getFieldU32(sfHookStateCount) == 256;
    set(true, 0, 256, tt);
    return filled;
}

}  // namespace test
}  // namespace ripple

#endif
