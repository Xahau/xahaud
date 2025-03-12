//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2025 XRPL Labs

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

// End-to-end tests for "pwa" ports over real sockets: startup validation,
// proxy and X-Forwarded-For rules, routing, the bare-zone redirect, custom
// domains (against an in-process DNS server), lists, headers, ETag/304,
// pwa_info, and the browser-Origin admin hardening.

// End-to-end tests for "pwa" ports over real sockets: startup validation,
// proxy and X-Forwarded-For rules, routing, the bare-zone redirect, custom
// domains (against an in-process DNS server), lists, headers, ETag/304 and
// pwa_info.

#include <test/jtx.h>
#include <test/jtx/JSONRPCClient.h>
#include <test/jtx/envconfig.h>

#include <xrpld/core/Config.h>
#include <xrpld/rpc/ServerHandler.h>

#include <xrpl/basics/FileUtilities.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/base64.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/test/yield_to.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SystemParameters.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/resource/Fees.h>
#include <xrpl/resource/ResourceManager.h>
#include <xrpl/resource/Tuning.h>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/asio.hpp>
#include <boost/beast/http.hpp>

#include <array>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>

namespace ripple {
namespace test {

// A recursive resolver stand-in: answers TXT queries for
// "_xahau-pwa.<host>" from a table, on its own thread. Mode::large answers
// are truncated over UDP and served over TCP, padded past 4096 bytes.
class FakeDNS
{
public:
    enum class Mode { answer, nxdomain, servfail, large };
    struct Entry
    {
        Mode mode = Mode::answer;
        std::vector<std::string> txt;  // one TXT RR each
    };

    FakeDNS()
        : socket_(
              io_,
              boost::asio::ip::udp::endpoint(
                  boost::asio::ip::make_address(getEnvLocalhostAddr()),
                  0))
        , acceptor_(
              io_,
              boost::asio::ip::tcp::endpoint(
                  socket_.local_endpoint().address(),
                  socket_.local_endpoint().port()))
    {
        receive();
        accept();
        thread_ = std::thread([this] { io_.run(); });
    }

    ~FakeDNS()
    {
        boost::asio::post(io_, [this] {
            boost::system::error_code ec;
            socket_.close(ec);
            acceptor_.close(ec);
        });
        thread_.join();
    }

    std::string
    address() const  // as a "resolver" value
    {
        auto const ep = socket_.local_endpoint();
        auto const a = ep.address().to_string();
        return (ep.address().is_v6() ? "[" + a + "]" : a) + ":" +
            std::to_string(ep.port());
    }

    void
    set(std::string const& host, Entry e)
    {
        std::lock_guard lock(mutex_);
        table_[host] = std::move(e);
    }

    int
    queries(std::string const& host)
    {
        std::lock_guard lock(mutex_);
        return seen_[host];
    }

private:
    void
    receive()
    {
        socket_.async_receive_from(
            boost::asio::buffer(buf_),
            from_,
            [this](boost::system::error_code ec, std::size_t n) {
                if (ec)
                    return;
                auto const r = answer(buf_.data(), n, false);
                if (!r.empty())
                    socket_.send_to(boost::asio::buffer(r), from_, 0, ec);
                receive();
            });
    }

    void
    accept()
    {
        acceptor_.async_accept(
            [this](
                boost::system::error_code ec, boost::asio::ip::tcp::socket s) {
                if (ec)
                    return;
                // One query, each message preceded by its length.
                std::array<std::uint8_t, 2> len{};
                boost::asio::read(s, boost::asio::buffer(len), ec);
                std::vector<std::uint8_t> q(ec ? 0 : len[0] * 256 + len[1]);
                if (!ec)
                    boost::asio::read(s, boost::asio::buffer(q), ec);
                auto r = ec ? std::vector<std::uint8_t>{}
                            : answer(q.data(), q.size(), true);
                if (!r.empty())
                {
                    len[0] = static_cast<std::uint8_t>(r.size() >> 8);
                    len[1] = static_cast<std::uint8_t>(r.size() & 0xff);
                    r.insert(r.begin(), len.begin(), len.end());
                    boost::asio::write(s, boost::asio::buffer(r), ec);
                }
                accept();
            });
    }

    // The response to a query, empty if there is none.
    std::vector<std::uint8_t>
    answer(std::uint8_t const* query, std::size_t n, bool tcp)
    {
        std::size_t pos = 12;
        std::vector<std::string> labels;
        while (pos < n && query[pos] != 0)
        {
            auto const len = query[pos];
            if (pos + 1 + len > n)
                return {};
            labels.emplace_back(
                reinterpret_cast<char const*>(&query[pos + 1]), len);
            pos += 1 + len;
        }
        pos += 1 + 4;
        if (pos > n || labels.size() < 2 || labels.front() != "_xahau-pwa")
            return {};
        std::string host;
        for (std::size_t i = 1; i < labels.size(); ++i)
            host += (i > 1 ? "." : "") + labels[i];

        Entry e{Mode::nxdomain, {}};
        {
            std::lock_guard lock(mutex_);
            ++seen_[host];
            if (auto it = table_.find(host); it != table_.end())
                e = it->second;
        }
        bool const truncated = e.mode == Mode::large && !tcp;
        bool const padded = e.mode == Mode::large && tcp;
        std::vector<std::uint8_t> r(query, query + pos);
        r[2] = truncated ? 0x83 : 0x81;
        r[3] = 0x80 |
            (e.mode == Mode::nxdomain       ? 3
                 : e.mode == Mode::servfail ? 2
                                            : 0);
        auto const an = e.mode == Mode::answer || padded ? e.txt.size() : 0;
        r[6] = 0;
        r[7] = static_cast<std::uint8_t>(an + (padded ? 1 : 0));
        r[8] = r[9] = r[10] = r[11] = 0;
        auto put16 = [&](std::uint16_t x) {
            r.push_back(static_cast<std::uint8_t>(x >> 8));
            r.push_back(static_cast<std::uint8_t>(x & 0xff));
        };
        for (std::size_t i = 0; i < an; ++i)
        {
            r.push_back(0xC0);  // pointer to the question name
            r.push_back(12);
            put16(16);
            put16(1);
            put16(0);
            put16(300);
            put16(static_cast<std::uint16_t>(e.txt[i].size() + 1));
            r.push_back(static_cast<std::uint8_t>(e.txt[i].size()));
            r.insert(r.end(), e.txt[i].begin(), e.txt[i].end());
        }
        if (padded)
        {
            // One more TXT RR, of 20 strings of 255 characters.
            r.push_back(0xC0);
            r.push_back(12);
            put16(16);
            put16(1);
            put16(0);
            put16(300);
            put16(20 * 256);
            for (int i = 0; i < 20; ++i)
            {
                r.push_back(255);
                r.insert(r.end(), 255, 'x');
            }
        }
        return r;
    }

    boost::asio::io_context io_;
    boost::asio::ip::udp::socket socket_;
    boost::asio::ip::tcp::acceptor acceptor_;
    boost::asio::ip::udp::endpoint from_;
    std::array<std::uint8_t, 2048> buf_{};
    std::thread thread_;
    std::mutex mutex_;
    std::map<std::string, Entry> table_;
    std::map<std::string, int> seen_;
};

class PWAServe_test : public beast::unit_test::suite,
                      public beast::test::enable_yield_to
{
    using response_t =
        boost::beast::http::response<boost::beast::http::string_body>;
    using Headers = std::vector<std::pair<std::string, std::string>>;

    static constexpr char const* zone = "pwa.test";
    static constexpr char const* xff = "203.0.113.7";

    static std::string
    doc()
    {
        return "<!DOCTYPE html>\n<html><head><title>t</title></head><body>"
               "<script>1</script></body></html>\n";
    }

    static std::string
    lower(std::string const& s)
    {
        return boost::algorithm::to_lower_copy(s);
    }

    // The account's own host label: pwa + its decimal AccountIndex.
    static std::string
    label(jtx::Env& env, jtx::Account const& a)
    {
        return "pwa" + std::to_string((*env.le(a))[sfAccountIndex]);
    }

    // A config with a working pwa port behind a "proxy" at the test's own
    // address. `tweak` may edit the config, [port_pwa] included.
    static std::unique_ptr<Config>
    pwaConfig(std::function<void(Config&)> const& tweak = {})
    {
        auto cfg = jtx::envconfig();
        (*cfg)["server"].append("port_pwa");
        auto& s = (*cfg)["port_pwa"];
        s.set("ip", getEnvLocalhostAddr());
        s.set("port", "0");
        s.set("protocol", "pwa");
        s.set("secure_gateway", getEnvLocalhostAddr());
        s.set("domain", zone);
        if (tweak)
            tweak(*cfg);
        return cfg;
    }

    // Send raw bytes to a port and read until the server closes (or 5s).
    std::string
    exchange(
        jtx::Env& env,
        std::string const& raw,
        boost::asio::yield_context& yield,
        std::string const& section = "port_pwa")
    {
        using namespace boost::asio;
        auto const ip = *env.app().config()[section].get<std::string>("ip");
        auto const port =
            *env.app().config()[section].get<std::uint16_t>("port");
        boost::system::error_code ec;
        io_context& ioc = get_io_context();
        ip::tcp::socket sock{ioc};
        sock.async_connect(
            ip::tcp::endpoint{ip::make_address(ip), port}, yield[ec]);
        if (!BEAST_EXPECT(!ec))
            return {};
        async_write(sock, buffer(raw), yield[ec]);
        if (!BEAST_EXPECT(!ec))
            return {};
        steady_timer timer{ioc};
        timer.expires_after(std::chrono::seconds(5));
        timer.async_wait([&](boost::system::error_code const& e) {
            if (!e)
                sock.close();
        });
        std::string out;
        std::array<char, 4096> buf;
        for (;;)
        {
            auto const n = sock.async_read_some(buffer(buf), yield[ec]);
            out.append(buf.data(), n);
            if (ec)
                break;
        }
        timer.cancel();
        return out;
    }

    // A request for `target` at `host`, with X-Forwarded-For unless the
    // caller supplied headers of its own.
    static std::string
    raw(std::string const& host,
        std::string const& target,
        Headers const& headers = {{"X-Forwarded-For", xff}},
        std::string const& method = "GET",
        std::string const& body = "")
    {
        std::string r = method + " " + target + " HTTP/1.1\r\n";
        if (!host.empty())
            r += "Host: " + host + "\r\n";
        for (auto const& [k, v] : headers)
            r += k + ": " + v + "\r\n";
        if (!body.empty())
            r += "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\n";
        return r + "\r\n" + body;
    }

    static std::optional<response_t>
    parse(std::string const& s)
    {
        boost::beast::http::response_parser<boost::beast::http::string_body> p;
        p.eager(true);
        boost::system::error_code ec;
        p.put(boost::asio::buffer(s), ec);
        if (!ec && !p.is_done())
            p.put_eof(ec);
        if (ec || !p.is_done())
            return std::nullopt;
        return p.release();
    }

    response_t
    get(jtx::Env& env,
        std::string const& host,
        std::string const& target,
        boost::asio::yield_context& yield,
        Headers const& headers = {{"X-Forwarded-For", xff}},
        std::string const& method = "GET")
    {
        auto const s = exchange(env, raw(host, target, headers, method), yield);
        auto r = parse(s);
        BEAST_EXPECTS(r.has_value(), s);
        return r ? std::move(*r) : response_t{};
    }

    // The document at the account's own host.
    response_t
    getDoc(
        jtx::Env& env,
        jtx::Account const& a,
        boost::asio::yield_context& yield,
        Headers const& headers = {{"X-Forwarded-For", xff}})
    {
        return get(
            env, label(env, a) + "." + zone, "/" + a.human(), yield, headers);
    }

    static std::string
    hdr(response_t const& r, std::string const& name)
    {
        auto const it = r.find(name);
        return it == r.end()
            ? std::string{}
            : std::string(it->value().data(), it->value().size());
    }

    static bool
    html(response_t const& r)
    {
        return r.result_int() == 200 &&
            hdr(r, "Content-Type") == "text/html; charset=utf-8";
    }

    static void
    publish(jtx::Env& env, jtx::Account const& a, std::string const& d)
    {
        using namespace jtx;
        auto jt = noop(a);
        jt[sfAppLoader.fieldName] = strHex(d);
        env(jt, fee(XRP(1)));
        env.close();
    }

    Json::Value
    info(jtx::Env& env, std::string const& params = "{}")
    {
        return env.rpc("json", "pwa_info", params)[jss::result];
    }

    /** The result of the admin RPC pwa_list, given its JSON parameters. */
    Json::Value
    pwaList(jtx::Env& env, std::string const& params = "{}")
    {
        return env.rpc("json", "pwa_list", params)[jss::result];
    }

    //--------------------------------------------------------------------------

    void
    testConfigValidation()
    {
        testcase("configuration is validated at startup");
        // What the server does at startup: the ports, then the PWA policy.
        auto accepts = [&](std::function<void(Config&)> const& tweak) {
            try
            {
                auto const cfg = pwaConfig(tweak);
                auto setup = setup_ServerHandler(*cfg, std::stringstream{});
                setup_PWAPolicy(*cfg, setup, std::stringstream{});
                return true;
            }
            catch (std::exception const&)
            {
                return false;
            }
        };
        auto set = [](char const* k, std::string v) {
            return [=](Config& c) { c["port_pwa"].set(k, v); };
        };
        jtx::Account const a{"a"};

        BEAST_EXPECT(accepts({}));
        for (auto const& [k, v] :
             std::vector<std::pair<char const*, std::string>>{
                 {"protocol", "pwa,http"},
                 {"protocol", "pwa,ws"},
                 {"secure_gateway", ""},
                 {"secure_gateway", "0.0.0.0"},
                 {"secure_gateway", "::/0"},
                 {"admin", getEnvLocalhostAddr()},
                 {"admin_user", "u"},
                 {"user", "u"},
                 {"ssl_key", "/nonexistent"},
                 {"domain", ""},
                 {"domain", "pwa_test"},
                 {"domain", ".pwa.test"},
                 {"domain", "pwa..test"},
                 {"domain", "-pwa.test"},
                 {"domain", "pwa test"},
                 {"domain", std::string(64, 'a') + ".test"}})
            BEAST_EXPECTS(!accepts(set(k, v)), std::string(k) + "=" + v);
        BEAST_EXPECT(accepts(set("secure_gateway", "10.0.0.0/8")));
        BEAST_EXPECT(accepts(set("domain", "PWA.Test., apps.example.net")));

        for (auto const& [k, v] :
             std::vector<std::pair<char const*, std::string>>{
                 {"custom_domains", "2"},
                 {"coop", "none"},
                 {"resolver", "localhost"},
                 {"resolver", "0.0.0.0"},
                 {"resolver", "::1"}})
            BEAST_EXPECTS(!accepts(set(k, v)), std::string(k) + "=" + v);
        BEAST_EXPECT(accepts(set("custom_domains", "1")));
        for (auto const v :
             {"same-origin", "same-origin-allow-popups", "unsafe-none"})
            BEAST_EXPECT(accepts(set("coop", v)));
        BEAST_EXPECT(accepts(set("resolver", "127.0.0.1:5353")));

        // pwa settings belong to pwa ports only.
        for (auto const& [k, v] :
             std::vector<std::pair<char const*, std::string>>{
                 {"domain", zone},
                 {"custom_domains", "1"},
                 {"coop", "same-origin"},
                 {"resolver", "127.0.0.1"}})
            BEAST_EXPECTS(
                !accepts(
                    [k = k, v = v](Config& c) { c["port_rpc"].set(k, v); }),
                k);

        // Lists: one r-address per line, and never on both.
        for (auto const& line :
             {std::string("not-an-address"), toBase58(AccountID{})})
            BEAST_EXPECTS(
                !accepts([=](Config& c) { c["pwa_allowlist"].append(line); }),
                line);
        BEAST_EXPECT(!accepts(
            [&](Config& c) { c["pwa_blocklist"].append(strHex(a.id())); }));
        BEAST_EXPECT(!accepts([&](Config& c) {
            c["pwa_allowlist"].append(a.human());
            c["pwa_blocklist"].append(a.human());
        }));

        // The lists file need not exist yet, but its directory must; what it
        // holds must parse, and count with the cfg's lists.
        beast::temp_dir td;
        auto withFile = [&](std::string const& text,
                            std::function<void(Config&)> const& more = {}) {
            auto const f = td.file("lists.txt");
            boost::system::error_code ec;
            writeFileContents(ec, f, text);
            return accepts([&](Config& c) {
                c[SECTION_PWA_LIST_FILE].legacy(f);
                if (more)
                    more(c);
            });
        };
        BEAST_EXPECT(withFile("# nothing listed\n"));
        BEAST_EXPECT(withFile(
            " [pwa_allowlist]\r\n" + a.human() + "\r\n[pwa_blocklist]\n"));
        for (auto const& bad :
             {a.human() + "\n",
              "[pwa_list_providers]\n" + a.human() + "\n",
              std::string("[pwa_blocklist]\nnot-an-address\n"),
              "[pwa_blocklist]\n" + toBase58(AccountID{}) + "\n",
              "[pwa_allowlist]\n" + a.human() + "\n[pwa_blocklist]\n" +
                  a.human() + "\n"})
            BEAST_EXPECTS(!withFile(bad), bad);
        BEAST_EXPECT(!withFile(
            "[pwa_allowlist]\n" + a.human() + "\n",
            [&](Config& c) { c["pwa_blocklist"].append(a.human()); }));
        BEAST_EXPECT(accepts([&](Config& c) {
            c[SECTION_PWA_LIST_FILE].legacy(td.file("absent.txt"));
        }));
        BEAST_EXPECT(!accepts([&](Config& c) {
            c[SECTION_PWA_LIST_FILE].legacy(td.file("absent/lists.txt"));
        }));
        BEAST_EXPECT(!accepts(
            [&](Config& c) { c[SECTION_PWA_LIST_FILE].legacy(td.path()); }));

        // A symbolic link is followed. Its target need not exist yet
        // either, since the first edit creates it, but the target's
        // directory must; and a link that leads nowhere is refused now
        // rather than at that first edit.
        auto const viaLink = [&](char const* name, char const* target) {
            return accepts([&](Config& c) {
                auto const link = td.file(name);
                boost::system::error_code ec;
                boost::filesystem::create_symlink(target, link, ec);
                BEAST_EXPECTS(!ec, ec.message());
                c[SECTION_PWA_LIST_FILE].legacy(link);
            });
        };
        BEAST_EXPECT(viaLink("to-lists", "lists.txt"));
        BEAST_EXPECT(viaLink("to-absent", "absent.txt"));
        BEAST_EXPECT(viaLink("to-link", "to-absent"));
        BEAST_EXPECT(!viaLink("to-nowhere", "absent/lists.txt"));
        BEAST_EXPECT(!viaLink("to-itself", "to-itself"));

        // The command line client builds its connection from
        // setup_ServerHandler and ignores what that throws, so the lists
        // must not be able to make it throw: a lists file broken by hand
        // would otherwise leave the client unable to find the node. Only
        // setup_PWAPolicy, which the server alone calls, reads them.
        {
            auto const f = td.file("broken.txt");
            boost::system::error_code ec;
            writeFileContents(ec, f, "[nope]\n");
            auto const cfg = pwaConfig([&](Config& c) {
                c[SECTION_PWA_LIST_FILE].legacy(f);
                c["pwa_allowlist"].append("not-an-address");
            });
            ServerHandler::Setup setup;
            try
            {
                setup = setup_ServerHandler(*cfg, std::stringstream{});
                pass();
            }
            catch (std::exception const&)
            {
                fail("setup_ServerHandler read the PWA lists");
            }
            BEAST_EXPECT(!setup.client.ip.empty());
            BEAST_EXPECT(
                setup.pwaPolicy == PWAPolicy{} && setup.pwaListsFile.empty());
            try
            {
                setup_PWAPolicy(*cfg, setup, std::stringstream{});
                fail("setup_PWAPolicy accepted broken lists");
            }
            catch (std::exception const&)
            {
                pass();
            }
        }
    }

    void
    testServe(boost::asio::yield_context& yield)
    {
        testcase("serve, headers, ETag, HEAD, validated state only");
        using namespace jtx;
        Env env{*this, pwaConfig()};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(1000), alice, bob);
        publish(env, alice, doc());

        auto const r = getDoc(env, alice, yield);
        BEAST_EXPECT(html(r));
        BEAST_EXPECT(r.body() == doc());
        BEAST_EXPECT(hdr(r, "Connection") == "close");
        BEAST_EXPECT(hdr(r, "Server") == systemName);
        BEAST_EXPECT(
            hdr(r, "Content-Security-Policy").rfind("sandbox ", 0) == 0);
        BEAST_EXPECT(hdr(r, "X-Frame-Options") == "DENY");
        BEAST_EXPECT(hdr(r, "Cross-Origin-Opener-Policy") == "same-origin");
        {
            // The operator may relax the policy so that popups the document
            // opens keep window.opener (#911).
            Env env2{*this, pwaConfig([](Config& c) {
                         c["port_pwa"].set("coop", "same-origin-allow-popups");
                     })};
            env2.fund(XRP(1000), alice);
            publish(env2, alice, doc());
            BEAST_EXPECT(
                hdr(getDoc(env2, alice, yield), "Cross-Origin-Opener-Policy") ==
                "same-origin-allow-popups");
        }
        BEAST_EXPECT(hdr(r, "X-Content-Type-Options") == "nosniff");
        BEAST_EXPECT(hdr(r, "Cache-Control") == "no-cache");
        // What a client needs to vet the document against a second node.
        BEAST_EXPECT(
            hdr(r, "X-NetworkID") ==
            std::to_string(env.app().config().NETWORK_ID));
        BEAST_EXPECT(
            hdr(r, "X-LedgerSeq") == std::to_string(env.closed()->seq()));
        BEAST_EXPECT(
            hdr(r, "X-LedgerHash") == to_string(env.closed()->info().hash));
        BEAST_EXPECT(hdr(r, "X-PWASeq") == "1");
        auto const etag = hdr(r, "ETag");
        BEAST_EXPECT(
            etag ==
            "\"" +
                to_string(
                    (*env.le(keylet::appLoader(alice.id())))[sfPreviousTxnID]) +
                "\"");

        // If-None-Match: the tag, or *; a stale tag is served.
        for (auto const& v : {etag, std::string("*")})
        {
            auto const m = getDoc(
                env,
                alice,
                yield,
                {{"X-Forwarded-For", xff}, {"If-None-Match", v}});
            BEAST_EXPECTS(m.result_int() == 304 && m.body().empty(), v);
            BEAST_EXPECT(hdr(m, "ETag") == etag && !m.has_content_length());
        }
        BEAST_EXPECT(html(getDoc(
            env,
            alice,
            yield,
            {{"X-Forwarded-For", xff}, {"If-None-Match", "\"old\""}})));

        // A new version changes the ETag and the sequence.
        publish(env, alice, "<html><body>2</body></html>");
        auto const r2 = getDoc(env, alice, yield);
        BEAST_EXPECT(html(r2) && hdr(r2, "ETag") != etag);
        BEAST_EXPECT(hdr(r2, "X-PWASeq") == "2");

        // HEAD: the GET's headers, Content-Length included, no body.
        {
            auto const s = exchange(
                env,
                raw(label(env, alice) + "." + zone,
                    "/" + alice.human(),
                    {{"X-Forwarded-For", xff}},
                    "HEAD"),
                yield);
            BEAST_EXPECT(s.rfind("HTTP/1.1 200 ", 0) == 0);
            BEAST_EXPECT(
                s.find(
                    "\r\nContent-Length: " +
                    std::to_string(
                        std::string("<html><body>2</body></html>").size()) +
                    "\r\n") != std::string::npos);
            BEAST_EXPECT(s.find("\r\n\r\n") + 4 == s.size());
        }

        // Only validated state: bob's loader is not served until the ledger
        // holding it closes.
        {
            auto jt = noop(bob);
            jt[sfAppLoader.fieldName] = strHex(doc());
            env(jt, fee(XRP(1)));
            BEAST_EXPECT(getDoc(env, bob, yield).result_int() == 404);
            env.close();
            BEAST_EXPECT(html(getDoc(env, bob, yield)));
        }
    }

    void
    testRouting(boost::asio::yield_context& yield)
    {
        testcase("routing, redirect and methods");
        using namespace jtx;
        Env env{*this, pwaConfig([](Config& c) {
                    c["port_pwa"].set("domain", "pwa.test, Apps.Example.");
                })};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(1000), alice, bob);
        publish(env, alice, doc());
        auto const a = alice.human();
        auto const la = label(env, alice);
        auto const ua = boost::algorithm::to_upper_copy(la);
        auto const wrong =
            "pwa" + std::to_string((*env.le(alice))[sfAccountIndex] + 1);

        // Served: pwa<index> label (any case) with the exact address in the
        // path; either zone; port, trailing dot, one trailing slash and a
        // query string ignored.
        for (auto const& [host, t] :
             std::vector<std::pair<std::string, std::string>>{
                 {la + ".pwa.test", "/" + a},
                 {ua + ".PWA.TEST:443", "/" + a + "?v=1"},
                 {la + ".pwa.test.", "/" + a + "/"},
                 {la + ".apps.example:8443", "/" + a + "/?v=2&x=%2F"}})
            BEAST_EXPECTS(html(get(env, host, t, yield)), host + t);

        // Not a document: 404.
        for (auto const& [host, t] :
             std::vector<std::pair<std::string, std::string>>{
                 {"pwa.test", "/"},
                 {"pwa.test", "/" + lower(a)},  // path must be exact
                 {"pwa.test", "/" + a + "x"},
                 {"pwa.test", "/" + a + "/extra"},
                 {"pwa.test", "//" + a},
                 {"pwa.test", "/" + strHex(alice.id())},
                 {"pwa.test", "/" + toBase58(AccountID{})},
                 {"www.pwa.test", "/" + a},
                 {la + ".pwa.test", "/"},
                 {la + ".pwa.test", "/" + lower(a)},
                 {la + ".pwa.test", "/" + bob.human()},  // disagree
                 {la + ".pwa.test", "/" + a + "/index.html"},
                 {wrong + ".pwa.test", "/" + a},         // not alice's index
                 {la.substr(3) + ".pwa.test", "/" + a},  // no pwa prefix
                 {"pwa0" + la.substr(3) + ".pwa.test", "/" + a},  // leading 0
                 {"pwax.pwa.test", "/" + a},
                 {"pwa.pwa.test", "/" + a},
                 {la + ".other.test", "/" + a},  // not our zone
                 {la + ".pwa.test.evil", "/" + a},
                 {"x." + la + ".pwa.test", "/" + a}})
            BEAST_EXPECTS(
                get(env, host, t, yield).result_int() == 404, host + t);

        // No usable Host: 400. A port is echoed into redirects, so digits.
        for (auto const& host :
             {"",
              "[::1]:8088",
              "pwa_test",
              "a b.pwa.test",
              "pwa.test:",
              "pwa.test:x",
              "pwa.test:1234567"})
            BEAST_EXPECTS(
                get(env, host, "/" + a, yield).result_int() == 400, host);
        BEAST_EXPECT(
            exchange(
                env,
                raw("",
                    "/" + a,
                    {{"X-Forwarded-For", xff},
                     {"Host", "a.pwa.test"},
                     {"Host", "a.pwa.test"}}),
                yield)
                .rfind("HTTP/1.1 400 ", 0) == 0);

        // <zone>/<r-address>: 301 to the account's own host. Exact path,
        // port and query kept, scheme-relative, no loader needed (bob has
        // none). Following it works.
        auto const lb = label(env, bob);
        for (auto const& [host, t, location] :
             std::vector<std::tuple<std::string, std::string, std::string>>{
                 {"pwa.test", "/" + a, "//" + la + ".pwa.test/" + a},
                 {"PWA.TEST.", "/" + a + "/", "//" + la + ".pwa.test/" + a},
                 {"pwa.test:8443",
                  "/" + a + "?v=2&x=%2F",
                  "//" + la + ".pwa.test:8443/" + a + "?v=2&x=%2F"},
                 {"apps.example",
                  "/" + a + "/?q#f",
                  "//" + la + ".apps.example/" + a + "?q"},
                 {"pwa.test",
                  "/" + bob.human(),
                  "//" + lb + ".pwa.test/" + bob.human()}})
        {
            auto const r = get(env, host, t, yield);
            BEAST_EXPECTS(r.result_int() == 301, host + t);
            BEAST_EXPECTS(hdr(r, "Location") == location, hdr(r, "Location"));
            BEAST_EXPECT(hdr(r, "Cache-Control") == "public, max-age=86400");
            BEAST_EXPECT(
                hdr(r, "ETag").empty() && hdr(r, "Connection") == "close");
            auto const rest = location.substr(2);
            auto const slash = rest.find('/');
            auto const followed =
                get(env, rest.substr(0, slash), rest.substr(slash), yield);
            BEAST_EXPECTS(
                followed.result_int() ==
                    (t.find(bob.human()) == std::string::npos ? 200 : 404),
                location);
        }
        {
            auto const s = exchange(
                env,
                raw("pwa.test", "/" + a, {{"X-Forwarded-For", xff}}, "HEAD"),
                yield);
            BEAST_EXPECT(s.rfind("HTTP/1.1 301 ", 0) == 0);
            BEAST_EXPECT(s.find("\r\n\r\n") + 4 == s.size());
        }

        // Methods, and no websockets.
        for (auto const m : {"POST", "PUT", "DELETE", "OPTIONS"})
        {
            auto const r = parse(exchange(
                env,
                raw(la + ".pwa.test",
                    "/" + a,
                    {{"X-Forwarded-For", xff}},
                    m,
                    std::string(m) == "POST" ? R"({"method":"stop"})" : ""),
                yield));
            if (BEAST_EXPECTS(r, m))
                BEAST_EXPECTS(
                    r->result_int() == 405 && hdr(*r, "Allow") == "GET, HEAD",
                    m);
        }
        {
            std::array<std::uint8_t, 16> key{};
            auto const s = exchange(
                env,
                raw("node",
                    "/",
                    {{"Upgrade", "websocket"},
                     {"Connection", "upgrade"},
                     {"Sec-WebSocket-Version", "13"},
                     {"Sec-WebSocket-Key",
                      base64_encode(key.data(), key.size())},
                     {"X-Forwarded-For", xff}}),
                yield);
            BEAST_EXPECT(s.rfind("HTTP/1.1 403 ", 0) == 0);
            BEAST_EXPECT(
                s.find("\r\nServer: " + std::string(systemName) + "\r\n") !=
                std::string::npos);
        }
    }

    void
    testLists(boost::asio::yield_context& yield)
    {
        testcase("allowlist and blocklist");
        using namespace jtx;
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"}, dave{"dave"};
        auto status = [&](std::unique_ptr<Config> cfg,
                          std::vector<int> expect) {
            Env env{*this, std::move(cfg)};
            env.fund(XRP(1000), alice, bob, carol, dave);
            for (auto const& a : {alice, bob, carol})
                publish(env, a, doc());
            int i = 0;
            for (auto const& a : {alice, bob, carol, dave})
                BEAST_EXPECTS(
                    getDoc(env, a, yield).result_int() == expect[i++],
                    a.name());
        };
        // Open: everyone with a loader.
        status(pwaConfig(), {200, 200, 200, 404});
        // allowlist: only those (dave is listed but has no loader).
        status(
            pwaConfig([&](Config& c) {
                c["pwa_allowlist"].append(alice.human());
                c["pwa_allowlist"].append(dave.human());
            }),
            {200, 403, 403, 404});
        // blocklist, and blocklist wins over allowlist.
        status(
            pwaConfig(
                [&](Config& c) { c["pwa_blocklist"].append(bob.human()); }),
            {200, 403, 200, 404});
        status(
            pwaConfig([&](Config& c) {
                c["pwa_allowlist"].append(alice.human());
                c["pwa_allowlist"].append(bob.human());
                c["pwa_blocklist"].append(carol.human());
            }),
            {200, 200, 403, 403});
    }

    /** pwa_list end to end: edits reach the lists file and the pwa port at
        once, refused requests change nothing, hand edits and restarts are
        picked up, and a lists file behind a symbolic link is edited
        through it. */
    void
    testListRPC(boost::asio::yield_context& yield)
    {
        testcase("pwa_list edits the lists at runtime, through the lists file");
        using namespace jtx;
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        beast::temp_dir td;
        auto const file = td.file("pwa-lists.txt");
        auto const cfg = [&] {
            return pwaConfig([&](Config& c) {
                c[SECTION_PWA_LIST_FILE].legacy(file);
                c["pwa_blocklist"].append(carol.human());
            });
        };
        using Names = std::set<std::string>;
        auto const names = [](Json::Value const& v) {
            Names out;
            for (auto const& e : v)
                out.insert(e.asString());
            return out;
        };
        auto const onDisk = [&] {
            boost::system::error_code ec;
            return getFileContents(ec, file);
        };
        auto const one = [](char const* key, Account const& a) {
            return std::string("{\"") + key + "\": \"" + a.human() + "\"}";
        };

        {
            Env env{*this, cfg()};
            env.fund(XRP(1000), alice, bob, carol);
            for (auto const& a : {alice, bob, carol})
                publish(env, a, doc());
            auto const status = [&](Account const& a) {
                return getDoc(env, a, yield).result_int();
            };

            // Nothing in the file yet, which need not exist; carol is fixed.
            auto r = pwaList(env);
            BEAST_EXPECT(r[jss::status] == "success" && r["changed"] == false);
            BEAST_EXPECT(
                r["allowlist"].size() == 0 && r["blocklist"].size() == 0);
            BEAST_EXPECT(names(r["cfg_blocklist"]) == Names{carol.human()});
            BEAST_EXPECT(!r.isMember("cfg_allowlist") && r["file"] == file);
            BEAST_EXPECT(!boost::filesystem::exists(file));

            // An edit is written to the file and applies at once.
            r = pwaList(env, one("block", bob));
            BEAST_EXPECT(r["changed"] == true);
            BEAST_EXPECT(names(r["blocklist"]) == Names{bob.human()});
            BEAST_EXPECT(
                onDisk().find("[pwa_blocklist]\n" + bob.human() + "\n") !=
                std::string::npos);
            BEAST_EXPECT(
                status(alice) == 200 && status(bob) == 403 &&
                status(carol) == 403);
            BEAST_EXPECT(pwaList(env, one("block", bob))["changed"] == false);

            // Removals come first, so a move is one step: never on neither.
            r = env.rpc(
                "pwa_list",
                "unblock",
                bob.human(),
                "allow",
                bob.human())[jss::result];
            BEAST_EXPECT(r["changed"] == true && r["blocklist"].size() == 0);
            BEAST_EXPECT(names(r["allowlist"]) == Names{bob.human()});
            BEAST_EXPECT(status(alice) == 403 && status(bob) == 200);

            // Refused whole: cfg entries, both lists, ambiguity, bad input.
            auto const text = onDisk();
            for (auto const& bad :
                 {one("unblock", carol),
                  one("allow", carol),
                  one("block", bob),
                  R"({"allow": [")" + alice.human() + R"("], "unallow": ")" +
                      alice.human() + R"("})",
                  R"({"block": [")" + alice.human() + R"(", "nope"]})",
                  std::string(R"({"allow": "rrrrrrrrrrrrrrrrrrrrrhoLvTp"})"),
                  std::string(R"({"allow": {}})"),
                  std::string(R"({"block": [1]})"),
                  std::string(R"({"reload": 1})")})
                BEAST_EXPECTS(
                    pwaList(env, bad)[jss::error] == "invalidParams", bad);
            BEAST_EXPECT(onDisk() == text);
            BEAST_EXPECT(status(alice) == 403 && status(bob) == 200);
            BEAST_EXPECT(
                env.rpc("pwa_list", "allow")[jss::error] == "invalidParams");
            BEAST_EXPECT(
                env.rpc("pwa_list", "add", alice.human())[jss::error] ==
                "invalidParams");
            BEAST_EXPECT(
                env.rpc("pwa_list", "reload", "reload")[jss::error] ==
                "invalidParams");

            // Hand edits wait for reload (or the next edit, which keeps them).
            {
                boost::system::error_code ec;
                writeFileContents(
                    ec,
                    file,
                    text + "[pwa_allowlist]\n" + alice.human() + "\n");
            }
            BEAST_EXPECT(status(alice) == 403);
            r = env.rpc("pwa_list", "reload")[jss::result];
            BEAST_EXPECT(r["changed"] == true);
            BEAST_EXPECT(
                names(r["allowlist"]) == Names({alice.human(), bob.human()}));
            BEAST_EXPECT(status(alice) == 200);

            // A file broken by hand is reported and changes nothing.
            auto const good = onDisk();
            {
                boost::system::error_code ec;
                writeFileContents(ec, file, good + "[nope]\n");
            }
            BEAST_EXPECT(
                pwaList(env, R"({"reload": true})")[jss::error] == "internal");
            BEAST_EXPECT(
                pwaList(env, one("unallow", bob))[jss::error] == "internal");
            BEAST_EXPECT(status(bob) == 200);
            {
                boost::system::error_code ec;
                writeFileContents(ec, file, good);
            }
        }

        // A restart picks the file up again.
        {
            Env env{*this, cfg()};
            auto const r = pwaList(env);
            BEAST_EXPECT(
                names(r["allowlist"]) == Names({alice.human(), bob.human()}) &&
                r["blocklist"].size() == 0);
        }

        // Without a lists file there is nothing to edit; and admin only.
        {
            Env env{*this, pwaConfig()};
            BEAST_EXPECT(!pwaList(env).isMember("file"));
            BEAST_EXPECT(
                pwaList(env, one("block", alice))[jss::error] ==
                "notSupported");
        }
        {
            Env env{*this, no_admin(cfg())};
            auto const jrc = makeJSONRPCClient(env.app().config());
            BEAST_EXPECT(jrc->invoke("pwa_list", Json::objectValue)[jss::result]
                             .isNull());
        }

        // A lists file that is a symbolic link is edited through it, even
        // when what it names is yet to be created: the first edit makes
        // the target and leaves the link alone.
        {
            namespace fs = boost::filesystem;
            auto const link = td.file("link.txt");
            auto const target = td.file("target.txt");
            boost::system::error_code ec;
            fs::create_symlink("target.txt", link, ec);
            BEAST_EXPECTS(!ec, ec.message());
            Env env{*this, pwaConfig([&](Config& c) {
                        c[SECTION_PWA_LIST_FILE].legacy(link);
                    })};
            BEAST_EXPECT(!fs::exists(target));
            auto r = pwaList(env, one("block", bob));
            BEAST_EXPECT(r[jss::status] == "success" && r["changed"] == true);
            BEAST_EXPECT(names(r["blocklist"]) == Names{bob.human()});
            BEAST_EXPECT(r["file"] == link);
            BEAST_EXPECT(fs::is_symlink(link) && fs::is_regular_file(target));
            BEAST_EXPECT(!fs::exists(target + ".tmp"));
            BEAST_EXPECT(
                getFileContents(ec, target)
                    .find("[pwa_blocklist]\n" + bob.human() + "\n") !=
                std::string::npos);
            // And again, now that the target exists.
            r = pwaList(env, one("unblock", bob));
            BEAST_EXPECT(r["changed"] == true && r["blocklist"].size() == 0);
            BEAST_EXPECT(fs::is_symlink(link) && fs::is_regular_file(target));
            BEAST_EXPECT(
                getFileContents(ec, target).find(bob.human()) ==
                std::string::npos);
        }
    }

    /** PWAPolicy::verdict against provider hook state written straight
        into an open ledger: which provider decides, what its data means,
        and how the local lists and a missing ledger come into it. */
    void
    testHookLists()
    {
        testcase("hook-controlled list providers");
        using namespace jtx;
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"}, dave{"dave"},
            p1{"p1"}, p2{"p2"};
        using V = std::optional<bool>;
        constexpr V ask = std::nullopt;
        auto check = [&](PWAPolicy policy,
                         std::array<V, 4> expect,
                         bool withView = true) {
            Env env{*this};
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                // What each provider's hook would state_set.
                auto put = [&](Account const& p, Account const& a, Blob v) {
                    // Account::id() returns by value: take one copy, or
                    // begin() and end() would be of two different
                    // temporaries.
                    AccountID const id = a.id();
                    uint256 key;
                    std::copy(id.begin(), id.end(), key.end() - id.size());
                    auto sle = std::make_shared<SLE>(
                        keylet::hookState(p.id(), key, pwaListNamespace));
                    sle->setFieldH256(sfHookStateKey, key);
                    sle->setFieldVL(sfHookStateData, v);
                    view.rawInsert(sle);
                };
                // The first byte is the verdict, 0 to block; the rest is
                // the provider's own and decides nothing.
                put(p1, alice, {0, 1});
                put(p1, bob, {1, 0});
                put(p2, alice, {1});
                put(p2, carol, {0});
                int i = 0;
                for (auto const& a : {alice, bob, carol, dave})
                    BEAST_EXPECTS(
                        policy.verdict(withView ? &view : nullptr, a.id()) ==
                            expect[i++],
                        a.name());
                return false;
            });
        };
        auto const providers = [&](PWALists cfg, PWALists file = {}) {
            PWAPolicy p;
            p.cfg = std::move(cfg);
            p.file = std::move(file);
            p.providers = {p1.id(), p2.id()};
            return p;
        };
        // First provider with an entry wins; no entry passes through.
        check(providers({}), {false, true, false, true});
        // Local lists first, cfg and file alike; listed nowhere falls to
        // the allowlist rule.
        check(
            providers({{alice.id()}, {bob.id()}}), {true, false, false, false});
        check(
            providers({{}, {bob.id()}}, {{alice.id()}, {}}),
            {true, false, false, false});
        // Without a view (the I/O thread's early check) providers are not
        // consulted: what the lists settle is settled, the rest is open.
        check(providers({}), {ask, ask, ask, ask}, false);
        check(
            providers({{alice.id()}, {bob.id()}}),
            {true, false, ask, ask},
            false);
        // With no providers the lists settle everything, view or not.
        PWAPolicy local;
        local.file = {{alice.id()}, {bob.id()}};
        check(local, {true, false, false, false}, false);
        check(local, {true, false, false, false});
        check(PWAPolicy{}, {true, true, true, true}, false);
    }

    void
    testProxy(boost::asio::yield_context& yield)
    {
        testcase("proxy, X-Forwarded-For and metering");
        using namespace jtx;
        Env env{*this, pwaConfig()};
        Account const alice{"alice"};
        env.fund(XRP(1000), alice);
        publish(env, alice, doc());
        auto with = [&](Headers const& h) {
            return getDoc(env, alice, yield, h).result_int();
        };

        // Missing or unusable: 400. Forwarded and X-User are not substitutes.
        BEAST_EXPECT(with({}) == 400);
        BEAST_EXPECT(with({{"Forwarded", "for=203.0.113.7"}}) == 400);
        for (auto const v :
             {"",
              "unknown",
              "1.2.3",
              "0.0.0.0",
              "::",
              "203.0.113.7:4711",
              "1.2.3.4, ",
              "host.example"})
            BEAST_EXPECTS(with({{"X-Forwarded-For", v}}) == 400, v);
        // The rightmost entry (of the last header) is the client.
        for (auto const v :
             {"203.0.113.7",
              " 203.0.113.7 ",
              "2001:db8::1",
              "garbage, 203.0.113.7",
              "::ffff:203.0.113.7"})
            BEAST_EXPECTS(with({{"X-Forwarded-For", v}}) == 200, v);
        BEAST_EXPECT(
            with(
                {{"X-Forwarded-For", "1.1.1.1"},
                 {"X-Forwarded-For", "x, 203.0.113.7"}}) == 200);
        BEAST_EXPECT(
            with(
                {{"X-Forwarded-For", "203.0.113.7"},
                 {"X-Forwarded-For", "unknown"}}) == 400);

        // Not from a secure_gateway address: 403.
        {
            Env env2{*this, pwaConfig([](Config& c) {
                         c["port_pwa"].set("secure_gateway", "10.255.255.254");
                     })};
            env2.fund(XRP(1000), alice);
            publish(env2, alice, doc());
            BEAST_EXPECT(getDoc(env2, alice, yield).result_int() == 403);
        }

        // Metering: the forwarded client is billed, not the proxy, an IPv6
        // client per /64, and a miss costs what a hit does. Push a client
        // close to the drop threshold, then a few misses tip it over.
        // Funded so it has a host label, but never publishes: every GET is
        // a miss.
        Account const nobody{"nobody"};
        env.fund(XRP(1000), nobody);
        env.close();
        // The resource clock has one-second granularity and each tick
        // decays ~1/32 of the balance, far more than the few-miss margin
        // left below the drop threshold. Arm the client just after a tick
        // so the misses normally land before the next one.
        auto nearDrop = [&](std::string const& ip, int misses) {
            auto const t0 = stopwatch().now();
            while (stopwatch().now() == t0)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            auto c = env.app().getResourceManager().newInboundEndpoint(
                beast::IP::Endpoint::from_string(ip));
            c.charge(Resource::Charge(
                Resource::dropThreshold * Resource::decayWindowSeconds -
                    misses *
                        (20 + 400),  // feeReferenceRPC + feeMediumBurdenRPC
                "test"));
        };
        // Throttled (503) after at least one miss (404), well before the
        // ~60 misses a decay tick would require.
        auto throttles = [&](std::string const& client) {
            for (int i = 0; i < 10; ++i)
            {
                auto const s =
                    getDoc(env, nobody, yield, {{"X-Forwarded-For", client}})
                        .result_int();
                if (s == 503)
                    return i > 0;
                if (s != 404)
                    return false;
            }
            return false;
        };
        // On a loaded runner a tick can still land mid-attempt; retry with
        // a fresh client (an armed one cannot be re-armed without starting
        // over the threshold). A real regression fails every attempt.
        auto eventually = [](auto&& attempt) {
            for (int n = 0; n < 5; ++n)
                if (attempt(n))
                    return true;
            return false;
        };
        BEAST_EXPECT(eventually([&](int n) {
            auto const ip = "198.51.100." + std::to_string(9 + n);
            nearDrop(ip, 3);
            return throttles(ip);
        }));
        BEAST_EXPECT(
            with({{"X-Forwarded-For", "203.0.113.7"}}) ==
            200);  // others unaffected
        int successfulPrefix = -1;
        BEAST_EXPECT(eventually([&](int n) {
            auto const prefix = "2001:db8:1:" + std::to_string(2 + n) + ":";
            nearDrop(prefix + ":", 3);
            if (!throttles(prefix + "dead:beef::1"))  // same /64
                return false;
            successfulPrefix = 2 + n;
            return true;
        }));
        if (successfulPrefix >= 0)
        {
            auto const adjacent =
                "2001:db8:1:" + std::to_string(successfulPrefix + 1) + "::1";
            BEAST_EXPECT(with({{"X-Forwarded-For", adjacent}}) == 200);
        }
    }

    void
    testCustomDomains(boost::asio::yield_context& yield)
    {
        testcase("custom domains: _xahau-pwa TXT record and Domain consent");
        using namespace jtx;
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        FakeDNS dns;
        Env env{*this, pwaConfig([&](Config& c) {
                    c["port_pwa"].set("custom_domains", "1");
                    c["port_pwa"].set("resolver", dns.address());
                    c["pwa_blocklist"].append(carol.human());
                })};
        env.fund(XRP(1000), alice, bob, carol);
        auto consent = [&](Account const& a, std::string const& d) {
            auto jt = noop(a);
            jt[sfDomain.fieldName] = strHex(d);
            env(jt);
            env.close();
        };
        publish(env, alice, doc());
        consent(alice, "App.Example.org");
        publish(env, bob, doc());  // no Domain
        publish(env, carol, doc());
        consent(carol, "blocked.example.org");

        using M = FakeDNS::Mode;
        dns.set("app.example.org", {M::answer, {alice.human()}});
        dns.set("sub.app.example.org", {M::answer, {alice.human()}});
        dns.set(
            "other.example.org",
            {M::answer, {"v=spf1 -all", " " + alice.human() + " "}});
        dns.set("nodomain.example.org", {M::answer, {bob.human()}});
        dns.set("blocked.example.org", {M::answer, {carol.human()}});
        dns.set("two.example.org", {M::answer, {alice.human(), bob.human()}});
        dns.set("empty.example.org", {M::answer, {}});
        dns.set("broken.example.org", {M::servfail, {}});

        // A miss is answered 429 at once, with a refresh; poll until the
        // lookup has landed in the cache.
        auto until = [&](std::string const& host, std::string const& t = "/") {
            response_t r;
            for (int i = 0; i < 50; ++i)
            {
                r = get(env, host, t, yield);
                if (r.result_int() != 429)
                    break;
                BEAST_EXPECT(hdr(r, "Retry-After") == "2");
                BEAST_EXPECT(
                    r.body().find("http-equiv=\"refresh\"") !=
                    std::string::npos);
                boost::asio::steady_timer wait{get_io_context()};
                wait.expires_after(std::chrono::milliseconds(100));
                wait.async_wait(yield);
            }
            return r;
        };

        // Served as the named account, same document and ETag as its own
        // host; the answer is cached, so the next request is immediate.
        auto const own = getDoc(env, alice, yield);
        auto const r = until("app.example.org");
        BEAST_EXPECT(
            html(r) && r.body() == doc() && hdr(r, "ETag") == hdr(own, "ETag"));
        BEAST_EXPECT(
            get(env, "app.example.org", "/", yield).result_int() == 200);
        BEAST_EXPECT(dns.queries("app.example.org") >= 1);
        BEAST_EXPECT(
            until("APP.Example.Org.:443", "/?utm=x").result_int() == 200);
        // A parent in Domain consents for the host.
        BEAST_EXPECT(html(until("sub.app.example.org")));

        // Only the root is a document; nothing under our zone reaches DNS.
        for (auto const& t : {"/" + alice.human(), std::string("/index.html")})
            BEAST_EXPECTS(until("app.example.org", t).result_int() == 404, t);
        for (auto const host : {"www.pwa.test", "x.y.pwa.test"})
            BEAST_EXPECTS(until(host).result_int() == 404, host);
        BEAST_EXPECT(dns.queries("www.pwa.test") == 0);

        // No usable record: 404. Resolver failure: 503. Named account must
        // consent with its Domain: 503. Lists apply: 403.
        for (auto const host :
             {"nothing.example.org", "empty.example.org", "two.example.org"})
            BEAST_EXPECTS(until(host).result_int() == 404, host);
        BEAST_EXPECT(until("broken.example.org").result_int() == 503);
        BEAST_EXPECT(until("other.example.org").result_int() == 503);
        BEAST_EXPECT(until("nodomain.example.org").result_int() == 503);
        BEAST_EXPECT(until("blocked.example.org").result_int() == 403);

        // Negative answers are cached; flush_dns picks up a changed record.
        auto const seen = dns.queries("nothing.example.org");
        BEAST_EXPECT(until("nothing.example.org").result_int() == 404);
        BEAST_EXPECT(dns.queries("nothing.example.org") == seen);
        dns.set("app.example.org", {M::answer, {bob.human()}});
        BEAST_EXPECT(until("app.example.org").result_int() == 200);
        BEAST_EXPECT(
            info(env, R"({"flush_dns": true})")["dns_flushed"].asUInt() >= 5);
        BEAST_EXPECT(until("app.example.org").result_int() == 503);

        auto const o = info(env)["outcomes"];
        BEAST_EXPECT(o["unknown_domain"] == "4");
        BEAST_EXPECT(o["dns_failed"] == "1");
        BEAST_EXPECT(o["domain_mismatch"] == "3");
        BEAST_EXPECT(o["blocked"] == "1");
        BEAST_EXPECT(o["dns_pending"].asString() != "0");
        BEAST_EXPECT(info(env)[jss::ports][0u]["custom_domains"] == true);

        // An answer larger than the lookup's buffer is a failed lookup, even
        // if the part that fits names a consenting account.
        dns.set("large.app.example.org", {M::large, {alice.human()}});
        BEAST_EXPECT(until("large.app.example.org").result_int() == 503);
        BEAST_EXPECT(info(env)["outcomes"]["dns_failed"] == "2");
    }

    void
    testPWAInfo(boost::asio::yield_context& yield)
    {
        testcase("pwa_info");
        using namespace jtx;
        Env env{*this, pwaConfig()};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(1000), alice, bob);
        publish(env, alice, doc());

        auto r = info(env);
        BEAST_EXPECT(r[jss::status] == "success" && r["requests"] == "0");
        BEAST_EXPECT(
            r[jss::ports].size() == 1 &&
            r[jss::ports][0u][jss::name] == "port_pwa");
        BEAST_EXPECT(r[jss::ports][0u]["domains"][0u] == zone);
        BEAST_EXPECT(r[jss::ports][0u]["custom_domains"] == false);
        BEAST_EXPECT(r[jss::ports][0u]["coop"] == "same-origin");

        auto const etag = hdr(getDoc(env, alice, yield), "ETag");
        getDoc(
            env,
            alice,
            yield,
            {{"X-Forwarded-For", xff}, {"If-None-Match", etag}});
        getDoc(env, bob, yield);
        get(env, zone, "/", yield);
        get(env, zone, "/" + alice.human(), yield);
        getDoc(env, alice, yield, {});
        r = info(env);
        BEAST_EXPECT(r["requests"] == "6");
        auto const& o = r["outcomes"];
        BEAST_EXPECT(
            o["served"] == "1" && o["not_modified"] == "1" &&
            o["not_found"] == "1");
        BEAST_EXPECT(
            o["bad_target"] == "1" && o["redirected"] == "1" &&
            o["no_forwarded_for"] == "1");
        BEAST_EXPECT(r["bytes_served"] == std::to_string(doc().size()));

        for (auto const bad : {R"({"reset": "yes"})", R"({"flush_dns": 1})"})
            BEAST_EXPECTS(info(env, bad)[jss::error] == "invalidParams", bad);
        BEAST_EXPECT(info(env, R"({"reset": true})")["requests"] == "6");
        BEAST_EXPECT(info(env)["requests"] == "0");

        // Command line, and admin only.
        getDoc(env, alice, yield);
        BEAST_EXPECT(
            env.rpc("pwa_info", "reset")[jss::result]["requests"] == "1");
        BEAST_EXPECT(env.rpc("pwa_info", "x")[jss::error] == "invalidParams");
        {
            Env env2{*this, jtx::no_admin(pwaConfig())};
            auto const jrc = makeJSONRPCClient(env2.app().config());
            BEAST_EXPECT(jrc->invoke("pwa_info", Json::objectValue)[jss::result]
                             .isNull());
        }
    }

public:
    void
    run() override
    {
        testConfigValidation();
        testHookLists();
        yield_to([&](boost::asio::yield_context& yield) {
            testServe(yield);
            testRouting(yield);
            testLists(yield);
            testListRPC(yield);
            testProxy(yield);
            testCustomDomains(yield);
            testPWAInfo(yield);
        });
    }
};

BEAST_DEFINE_TESTSUITE(PWAServe, rpc, ripple);

}  // namespace test
}  // namespace ripple
