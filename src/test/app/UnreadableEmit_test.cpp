#include <test/jtx.h>
#include <test/jtx/Env.h>
#include <test/jtx/hook.h>

#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/STPathSet.h>

#include <optional>

namespace ripple {
namespace test {

/*
    A Hook can emit() a Payment whose Paths step is `01` + 20 zero bytes. It
    parses, but its canonical serialization (`01 12 00 00`) does not parse
    back, which would leave the stored ltEMITTED_TXN (or the originating
    tx's metadata, for the multi-step "smuggle" variant) unreadable, so
    emit() returns EMISSION_FAILURE.

    Hook source (wasmcc, flags -DSMUG for the smuggle variant, -DCB for the
    callback variant). Hex below is the compiled, cleaned wasm.

#include <stdint.h>
extern int32_t _g(uint32_t, uint32_t);
extern int64_t accept(uint32_t, uint32_t, int64_t);
extern int64_t rollback(uint32_t, uint32_t, int64_t);
extern int64_t hook_param(uint32_t, uint32_t, uint32_t, uint32_t);
extern int64_t etxn_reserve(uint32_t);
extern int64_t prepare(uint32_t, uint32_t, uint32_t, uint32_t);
extern int64_t emit(uint32_t, uint32_t, uint32_t, uint32_t);

#ifdef SMUG
#define POFF 82
#define SMUGCHECK (tx[n - 1] == 0 && tx[n - 104] == 1 && tx[n - 83] == 1 && tx[n
- 62] == 0x31) #else #define POFF 21 #define SMUGCHECK (tx[n - 1] == 0 && tx[n -
22] == 1) #endif
#define GO(rc, name, patch)                                                  \
    {                                                                        \
        uint8_t tpl[300];                                                    \
        uint8_t tx[600];                                                     \
        uint8_t hash[32];                                                    \
        int64_t tn = hook_param((uint32_t)tpl, 300, (uint32_t)name, 3);      \
        rc = -1000;                                                          \
        if (tn > 0)                                                          \
        {                                                                    \
            int64_t n = prepare((uint32_t)tx, 600, (uint32_t)tpl, (uint32_t)tn);
\
            rc = -1001;                                                      \
            if (n >= 30)                                                     \
            {                                                                \
                rc = -1002;                                                  \
                if (!(patch) || (SMUGCHECK))                                 \
                {                                                            \
                    if (patch)                                               \
                    {                                                        \
                        uint8_t* p = tx + n - POFF;                          \
                        *(volatile uint64_t*)(p) = 0;                        \
                        *(volatile uint64_t*)(p + 8) = 0;                    \
                        *(volatile uint32_t*)(p + 16) = 0;                   \
                    }                                                        \
                    rc = emit((uint32_t)hash, 32, (uint32_t)tx, (uint32_t)n);\
                }                                                            \
            }                                                                \
        }                                                                    \
    }

#ifdef CB
int64_t cbak(uint32_t r)
{
    etxn_reserve(1);
    int64_t rc;
    GO(rc, "tpl", 1)
    return accept(0, 0, rc);
}
int64_t hook(uint32_t r)
{
    _g(1, 1);
    etxn_reserve(1);
    int64_t rc;
    GO(rc, "okk", 0)
    return accept(0, 0, rc);
}
#else
int64_t cbak(uint32_t r)
{
    return accept(0, 0, 0);
}
int64_t hook(uint32_t r)
{
    _g(1, 1);
    etxn_reserve(1);
    int64_t rc;
    GO(rc, "tpl", 1)
    return accept(0, 0, rc);
}
#endif
*/

namespace {

char const* const kPlainHex =
    "0061736d01000000011b0460037f7f7e017e60027f7f017f60017f017e60047f7f7f7f017e"
    "02540603656e76066163636570"
    "74000003656e76025f67000103656e760c6574786e5f72657365727665000203656e760a68"
    "6f6f6b5f706172616d00030365"
    "6e760770726570617265000303656e7604656d69740003030302020205030100020621057f"
    "01419088040b7f004184080b7f"
    "004180080b7f00419088040b7f004180080b070f02046362616b000604686f6f6b00070a8d"
    "8200028e800000410041004200"
    "1080808080000bf8810003017f027e027f23808080800041b0076b22012480808080004101"
    "41011081808080001a41011082"
    "808080001a0240024020014180056a41ac0241808880800041031083808080002202420159"
    "0d0042987821030c010b429778"
    "2103200141206a41d80420014180056a2002a71084808080002202421e530d004296782103"
    "2002a72204200141206a6a2205"
    "417f6a2d00000d002005416a6a2d00004101470d00200141206a20046a2205416b6a420037"
    "0300200541736a420037030020"
    "05417b6a410036020020014120200141206a200410858080800021030b4100410020031080"
    "808080002103200141b0076a24"
    "808080800020030b0b0b01004180080b0474706c00";

char const* const kSmugHex =
    "0061736d01000000011b0460037f7f7e017e60027f7f017f60017f017e60047f7f7f7f017e"
    "02540603656e76066163636570"
    "74000003656e76025f67000103656e760c6574786e5f72657365727665000203656e760a68"
    "6f6f6b5f706172616d00030365"
    "6e760770726570617265000303656e7604656d69740003030302020205030100020621057f"
    "01419088040b7f004184080b7f"
    "004180080b7f00419088040b7f004180080b070f02046362616b000604686f6f6b00070aac"
    "8200028e800000410041004200"
    "1080808080000b97820003017f027e027f23808080800041b0076b22012480808080004101"
    "41011081808080001a41011082"
    "808080001a0240024020014180056a41ac0241808880800041031083808080002202420159"
    "0d0042987821030c010b429778"
    "2103200141206a41d80420014180056a2002a71084808080002202421e530d004296782103"
    "2002a72204200141206a6a2205"
    "417f6a2d00000d00200541987f6a2d00004101470d00200541ad7f6a2d00004101470d0020"
    "0541426a2d00004131470d0020"
    "0141206a20046a220541ae7f6a4200370300200541b67f6a4200370300200541be7f6a4100"
    "36020020014120200141206a20"
    "0410858080800021030b4100410020031080808080002103200141b0076a24808080800020"
    "030b0b0b01004180080b047470"
    "6c00";

char const* const kCbHex =
    "0061736d01000000011b0460017f017e60047f7f7f7f017e60037f7f7e017e60027f7f017f"
    "02540603656e760c6574786e5f"
    "72657365727665000003656e760a686f6f6b5f706172616d000103656e7607707265706172"
    "65000103656e7604656d697400"
    "0103656e7606616363657074000203656e76025f670003030302000005030100020621057f"
    "01419088040b7f004188080b7f"
    "004180080b7f00419088040b7f004180080b070f02046362616b000604686f6f6b00070a9e"
    "830002ed810003017f027e027f"
    "23808080800041b0076b220124808080800041011080808080001a0240024020014180056a"
    "41ac0241808880800041031081"
    "8080800022024201590d0042987821030c010b4297782103200141206a41d8042001418005"
    "6a2002a7108280808000220242"
    "1e530d0042967821032002a72204200141206a6a2205417f6a2d00000d002005416a6a2d00"
    "004101470d00200141206a2004"
    "6a2205416b6a4200370300200541736a42003703002005417b6a4100360200200141202001"
    "41206a20041083808080002103"
    "0b4100410020031084808080002103200141b0076a24808080800020030baa810002017f02"
    "7e23808080800041b0076b2201"
    "248080808000410141011085808080001a41011080808080001a0240024020014180056a41"
    "ac024184888080004103108180"
    "80800022024201590d0042987821030c010b4297782103200141206a41d80420014180056a"
    "2002a71082808080002202421e"
    "530d0020014120200141206a2002a710838080800021030b41004100200310848080800021"
    "03200141b0076a248080808000"
    "20030b0b0f01004180080b0874706c006f6b6b00";

// accept() return code of a hook whose emit() returned EMISSION_FAILURE (-11)
constexpr std::uint64_t kEmissionFailureRC = 0x800000000000000BULL;
// emit() success returns the 32 byte hash length
constexpr std::uint64_t kEmitOkRC = 32;

}  // namespace

class UnreadableEmit_test : public beast::unit_test::suite
{
    static void
    override(Json::Value& jv)
    {
        jv[jss::Flags] = hsfOVERRIDE;
    }
    static void
    overrideCollect(Json::Value& jv)
    {
        jv[jss::Flags] = hsfOVERRIDE | hsfCOLLECT;
    }

    static void
    addParam(Json::Value& h, unsigned i, std::string const& name, Blob const& v)
    {
        auto& p = h[jss::HookParameters][i][jss::HookParameter];
        p[jss::HookParameterName] = strHex(name);
        p[jss::HookParameterValue] = strHex(makeSlice(v));
    }

    static int
    countEmitted(ReadView const& v)
    {
        int n = 0;
        for (auto const& sle : v.sles)
            if (sle->getType() == ltEMITTED_TXN)
                ++n;
        return n;
    }

    static Blob
    serialize(STObject const& t)
    {
        Serializer s;
        t.add(s);
        return Blob(s.slice().data(), s.slice().data() + s.size());
    }

    // IOU Payment template with one path step [bob]; the hook zeroes the
    // account after prepare(), giving `01 <20 zero bytes>`.
    static Blob
    poisonTpl(
        jtx::Account const& alice,
        jtx::Account const& bob,
        jtx::Account const& carol)
    {
        STObject t{sfGeneric};
        t.setFieldU16(sfTransactionType, ttPAYMENT);
        t.setFieldAmount(
            sfAmount, jtx::IOU(alice, to_currency("USD"))(10).value());
        t.setAccountID(sfDestination, carol.id());
        STPathSet ps;
        ps.push_back(
            STPath({STPathElement(bob.id(), Currency{}, AccountID{})}));
        t.setFieldPathSet(sfPaths, ps);
        return serialize(t);
    }

    // Plain XRP Payment alice -> bob (no paths): a healthy emit.
    static Blob
    cleanTpl(jtx::Account const& carol)
    {
        STObject t{sfGeneric};
        t.setFieldU16(sfTransactionType, ttPAYMENT);
        t.setFieldAmount(sfAmount, STAmount(XRPAmount(1000)));
        t.setAccountID(sfDestination, carol.id());
        return serialize(t);
    }

    // One path [A, B(zeroed by the hook), X(0x31, 60 bytes)] where X is
    // IndexNext(8) | E7 01 12 01 <zero20> 00 E1 (a nested object with its own
    // poison Paths) | 24 nop bytes | 01 10 (a UInt8 header whose value is the
    // path-end byte that follows). Generic parsing of the emitted tx then
    // reads the tail of the path as extra fields.
    static Blob
    smuggleTpl(
        jtx::Account const& alice,
        jtx::Account const& bob,
        jtx::Account const& carol)
    {
        std::vector<std::uint8_t> x = {
            0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
        x.push_back(0xE7);
        for (auto b : {0x01, 0x12, 0x01})
            x.push_back(b);
        x.insert(x.end(), 20, 0x00);
        x.push_back(0x00);
        x.push_back(0xE1);
        x.insert(x.end(), 24, 0x99);
        x.push_back(0x01);
        x.push_back(0x10);
        AccountID xa, xi;
        Currency xc;
        std::copy(x.begin(), x.begin() + 20, xa.begin());
        std::copy(x.begin() + 20, x.begin() + 40, xc.begin());
        std::copy(x.begin() + 40, x.begin() + 60, xi.begin());
        STObject t{sfGeneric};
        t.setFieldU16(sfTransactionType, ttPAYMENT);
        t.setFieldAmount(
            sfAmount, jtx::IOU(alice, to_currency("USD"))(10).value());
        t.setAccountID(sfDestination, carol.id());
        STPathSet ps;
        ps.push_back(STPath(
            {STPathElement(bob.id(), Currency{}, AccountID{}),
             STPathElement(alice.id(), Currency{}, AccountID{}),
             STPathElement(xa, xc, xi, true)}));
        t.setFieldPathSet(sfPaths, ps);
        return serialize(t);
    }

    static std::optional<std::uint64_t>
    hookRC(ReadView const& v, uint256 const& id)
    {
        auto const m = v.txRead(id).second;
        if (!m || !m->isFieldPresent(sfHookExecutions))
            return std::nullopt;
        auto const& execs = m->getFieldArray(sfHookExecutions);
        if (execs.empty())
            return std::nullopt;
        return execs[0].getFieldU64(sfHookReturnCode);
    }

    static bool
    succeeded(ReadView const& v, uint256 const& id)
    {
        auto const m = v.txRead(id).second;
        return m && m->getFieldU8(sfTransactionResult) == 0;
    }

    void
    closesSurvive(jtx::Env& env, int n = 3)
    {
        for (int i = 0; i < n; ++i)
        {
            auto const seq = env.closed()->seq();
            env.close();
            BEAST_EXPECT(env.closed()->seq() == seq + 1);
        }
    }

    // Closed ledgers (and their txs) stay readable.
    void
    readable(jtx::Env& env)
    {
        try
        {
            for (auto const& tx : env.closed()->txs)
                (void)tx;
            (void)countEmitted(*env.closed());
            pass();
        }
        catch (std::exception const& ex)
        {
            fail(ex.what());
        }
    }

    // strong: the hook runs on alice's own Invoke; weak: it runs as a weak
    // TSH of bob's Payment to alice.
    void
    testPoison(char const* name, bool smuggle, bool weak)
    {
        testcase(name);
        using namespace jtx;
        Env env{*this, supported_amendments()};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        Json::Value h = hso(
            smuggle ? kSmugHex : kPlainHex, weak ? overrideCollect : override);
        addParam(
            h,
            0,
            "tpl",
            smuggle ? smuggleTpl(alice, bob, carol)
                    : poisonTpl(alice, bob, carol));
        env(ripple::test::jtx::hook(alice, {{h}}, 0), fee(100'000'000));
        env.close();

        Json::Value jv;
        if (weak)
            jv = pay(bob, alice, XRP(10));
        else
        {
            jv[jss::TransactionType] = "Invoke";
            jv[jss::Account] = alice.human();
        }
        auto const jt = env.jt(jv, fee(XRP(1)));
        env.submit(jt);
        auto const txid = jt.stx->getTransactionID();
        env.close();

        BEAST_EXPECT(succeeded(*env.closed(), txid));
        BEAST_EXPECT(hookRC(*env.closed(), txid) == kEmissionFailureRC);
        BEAST_EXPECT(countEmitted(*env.closed()) == 0);
        readable(env);
        closesSurvive(env);
        readable(env);
    }

    // The same hook still emits a healthy tx.
    void
    testControl()
    {
        testcase("healthy emit still works");
        using namespace jtx;
        Env env{*this, supported_amendments()};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        // hook() emits "okk" (a plain Payment to bob); its callback emits
        // "tpl" (the poison one), which must be refused.
        Json::Value h = hso(kCbHex, override);
        addParam(h, 0, "tpl", poisonTpl(alice, bob, carol));
        addParam(h, 1, "okk", cleanTpl(bob));
        env(ripple::test::jtx::hook(alice, {{h}}, 0), fee(100'000'000));
        env.close();

        auto const before = env.balance(bob);
        Json::Value jv;
        jv[jss::TransactionType] = "Invoke";
        jv[jss::Account] = alice.human();
        auto const jt = env.jt(jv, fee(XRP(1)));
        env.submit(jt);
        auto const txid = jt.stx->getTransactionID();
        env.close();
        BEAST_EXPECT(succeeded(*env.closed(), txid));
        BEAST_EXPECT(hookRC(*env.closed(), txid) == kEmitOkRC);
        BEAST_EXPECT(countEmitted(*env.closed()) == 1);

        env.close();  // the emitted Payment is applied
        BEAST_EXPECT(countEmitted(*env.closed()) == 0);
        BEAST_EXPECT(env.balance(bob) == before + XRPAmount(1000));
        readable(env);
        closesSurvive(env);
    }

public:
    void
    run() override
    {
        testPoison("strong plain poison", false, false);
        testPoison("strong smuggled poison", true, false);
        testPoison("weak plain poison", false, true);
        testPoison("weak smuggled poison", true, true);
        testControl();
    }
};

BEAST_DEFINE_TESTSUITE(UnreadableEmit, app, ripple);

}  // namespace test
}  // namespace ripple
