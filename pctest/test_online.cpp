// Offline unit tests for app/online/* (URL parsing, BWA/Lampac JSON, NX Online Plugin v1,
// stable online:// source URI round-trip, quality picking).

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "online/lampac_provider.hpp"
#include "online/lampac_rch.hpp"
#include "online/nx_plugin_provider.hpp"
#include "online/online_types.hpp"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__,   \
                         #cond);                                             \
            return 1;                                                        \
        }                                                                    \
    } while (0)

int main()
{
    // 1. parseLampaPluginUrl variants
    {
        auto p1 = online::parseLampaPluginUrl("https://app.bwa.ad/online.js");
        CHECK(p1.baseUrl == "https://app.bwa.ad");
        CHECK(p1.token.empty());
        CHECK(p1.looksLikeJsScript);

        auto p2 = online::parseLampaPluginUrl("http://192.168.1.50:9118/online/js/tok_abc123");
        CHECK(p2.baseUrl == "http://192.168.1.50:9118");
        CHECK(p2.token == "tok_abc123");
        CHECK(p2.looksLikeJsScript);

        auto p3 = online::parseLampaPluginUrl("https://my.lampac.org/lite.js?token=xyz789");
        CHECK(p3.baseUrl == "https://my.lampac.org");
        CHECK(p3.token == "xyz789");
        CHECK(p3.looksLikeJsScript);

        auto p4 = online::parseLampaPluginUrl("192.168.1.10:9118/");
        CHECK(p4.baseUrl == "http://192.168.1.10:9118");
        CHECK(!p4.looksLikeJsScript);

        auto p5 = online::parseLampaPluginUrl("https://nb557.github.io/plugins/online_mod.js");
        CHECK(p5.baseUrl == "https://nb557.github.io/plugins");
        CHECK(p5.looksLikeJsScript);
    }

    // 2. BWA /lite/events parsing (real fixture from app.bwa.ad)
    {
        const std::string eventsJson = R"([
            {"balanser":"videodb","name":"VideoDB","uhd":true,"url":"/lite/videodb"},
            {"balanser":"hidden","name":"Hidden","show":false,"url":"/lite/hidden"},
            {"account_only":true,"balanser":"kinopub","bound":false,"name":"KinoPub","url":"/lite/kinopub"},
            {"account_only":false,"avoid":true,"balanser":"rezka","bound":false,"name":"Rezka","url":"/lite/rezka"},
            {"balanser":"torrserver","name":"TorrServer","url":"/lite/torrserver"}
        ])";

        auto bals = online::parseLampacEventsJson(eventsJson, "bwa", "https://app.bwa.ad", "");
        CHECK(bals.size() == 2);
        CHECK(bals[0].id == "videodb");
        CHECK(bals[0].url == "https://app.bwa.ad/lite/videodb?rjson=true");
        CHECK(bals[1].id == "rezka");
        CHECK(bals[1].avoid);

        // With token, account_only balancer is included
        auto balsTok = online::parseLampacEventsJson(eventsJson, "bwa", "https://app.bwa.ad", "t1");
        CHECK(balsTok.size() == 3);
    }

    // 3. BWA Format A page parsing (streams[] + src_seasons)
    {
        const std::string bwaSeriesJson = R"({
            "episodes": null,
            "src_seasons": [[1, 25], [2, 12]],
            "streams": [
                {"kind":"hls","quality":"720p","url":"https://cdn.bwa.ad/dub_720.m3u8","voice":"LostFilm"},
                {"kind":"hls","quality":"1080p","url":"https://cdn.bwa.ad/dub_1080.m3u8","voice":"LostFilm"},
                {"kind":"hls","quality":"480p","url":"https://cdn.bwa.ad/orig_480.m3u8","voice":""}
            ],
            "title": "Breaking Bad"
        })";

        auto pr = online::parseLampacPageJson(bwaSeriesJson, "https://app.bwa.ad", "", 1, 3, true);
        CHECK(pr.ok);
        CHECK(pr.perEpisodeMode);
        CHECK(pr.type == online::PageType::Episodes);
        CHECK(pr.seasons.size() == 2);
        CHECK(pr.seasons[0].number == 1);
        CHECK(pr.seasons[0].episodeCount == 25);
        CHECK(pr.entries.size() == 2);
        CHECK(pr.entries[0].voiceName == "LostFilm");
        CHECK(pr.entries[0].qualities.size() == 2);
        CHECK(pr.entries[0].qualities[0].label == "1080p");
        CHECK(pr.entries[0].url == "https://cdn.bwa.ad/dub_1080.m3u8");
        CHECK(pr.entries[1].voiceName == "Original");

        // BWA call resolve matching voice
        online::OnlineEntry callHint;
        callHint.voiceName = "LostFilm";
        callHint.season    = 1;
        callHint.episode   = 4;
        CHECK(online::parseLampacCallJson(bwaSeriesJson, "https://app.bwa.ad", "", callHint));
        CHECK(callHint.method == online::OnlineMethod::Play);
        CHECK(callHint.url == "https://cdn.bwa.ad/dub_1080.m3u8");
    }

    // 4. Classic Lampac Format B (type: episode, voice, data, quality map, headers, subtitles)
    {
        const std::string lampacJson = R"({
            "type": "episode",
            "voice": [
                {"name": "HDrezka Studio", "url": "/lite/rezka?t=1", "active": true},
                {"name": "Original", "url": "/lite/rezka?t=2", "active": false}
            ],
            "data": [
                {
                    "method": "call",
                    "url": "/lite/rezka/play?s=1&e=2",
                    "s": 1,
                    "e": 2,
                    "title": "Cat's in the Bag...",
                    "maxquality": "1080p",
                    "quality": {
                        "720p": "https://cdn.example/720.m3u8",
                        "1080p": "https://cdn.example/1080.m3u8"
                    },
                    "subtitles": [
                        {"label": "Russian", "lang": "ru", "url": "https://cdn.example/ru.vtt"}
                    ],
                    "headers": {
                        "Referer": "https://rezka.example/",
                        "User-Agent": "TestUA"
                    }
                }
            ]
        })";

        auto pr = online::parseLampacPageJson(lampacJson, "http://192.168.1.10:9118", "secret", 1, 2, true);
        CHECK(pr.ok);
        CHECK(!pr.perEpisodeMode);
        CHECK(pr.type == online::PageType::Episodes);
        CHECK(pr.voices.size() == 2);
        CHECK(pr.voices[0].active);
        CHECK(pr.voices[1].url == "http://192.168.1.10:9118/lite/rezka?t=2&rjson=true&token=secret");
        CHECK(pr.entries.size() == 1);
        const auto& e = pr.entries[0];
        CHECK(e.method == online::OnlineMethod::Call);
        CHECK(e.season == 1 && e.episode == 2);
        CHECK(e.voiceName == "HDrezka Studio");
        CHECK(e.qualities.size() == 2);
        CHECK(e.qualities[0].label == "1080p");
        CHECK(e.subtitles.size() == 1 && e.subtitles[0].lang == "ru");
        CHECK(e.headers.size() == 2);
    }

    // 5. NX Online Plugin v1 manifest & streams
    {
        const std::string manifest = R"({
            "schema": "nx-online/v1",
            "id": "custom-1",
            "name": "My Worker",
            "version": "1.0.0",
            "balancers": [{"id": "demo", "name": "Demo HLS"}],
            "endpoints": {"streams": "/streams", "resolve": "/resolve"}
        })";
        auto m = online::parseNxManifestJson(manifest);
        CHECK(m.valid);
        CHECK(m.name == "My Worker");
        CHECK(m.balancers.size() == 1);
        CHECK(m.balancers[0].id == "demo");

        const std::string streams = R"({
            "type": "movie",
            "items": [{
                "title": "Big Buck Bunny",
                "voice": "Original",
                "method": "play",
                "url": "https://test-streams.mux.dev/x36xhzz/x36xhzz.m3u8",
                "qualities": {
                    "2160p": "https://cdn.example/4k.m3u8",
                    "1080p": "https://cdn.example/1080.m3u8",
                    "720p": "https://cdn.example/720.m3u8"
                }
            }]
        })";
        auto pr = online::parseNxStreamsJson(streams, "https://worker.example");
        CHECK(pr.ok);
        CHECK(pr.type == online::PageType::Movie);
        CHECK(pr.entries.size() == 1);

        // Quality picking respects hide4k and preferHeight
        std::string qLbl;
        std::string u1 = online::pickBestQuality(pr.entries[0], 0, true, &qLbl);
        CHECK(qLbl == "1080p");
        CHECK(u1 == "https://cdn.example/1080.m3u8");

        std::string u2 = online::pickBestQuality(pr.entries[0], 720, false, &qLbl);
        CHECK(qLbl == "720p");
        CHECK(u2 == "https://cdn.example/720.m3u8");
    }

    // 6. online:// URI round-trip with Cyrillic & spaces
    {
        online::OnlineRef in{ "bwa_1", "videodb", "(RU) Кубик в Кубе" };
        std::string uri = online::makeOnlineSourceUri(in);
        online::OnlineRef out;
        CHECK(online::parseOnlineSourceUri(uri, out));
        CHECK(out.pluginId == in.pluginId);
        CHECK(out.balancerId == in.balancerId);
        CHECK(out.voiceName == in.voiceName);
    }

    // 7. Lampac RCH challenge detection + parseLampacPageJson rejection
    {
        const std::string chBody = R"({"rch":true,"nws":"wss://rc.bwa.ad/nws"})";
        auto ch = online::parseLampacRchChallenge(chBody);
        CHECK(ch.isRch);
        CHECK(ch.nwsUrl == "wss://rc.bwa.ad/nws");

        auto pr = online::parseLampacPageJson(chBody, "https://rc.bwa.ad", "", 0, 0, false);
        CHECK(!pr.ok);
        CHECK(!pr.error.empty());

        auto notCh = online::parseLampacRchChallenge(R"({"rch":false,"data":[{"method":"play","url":"https://x/1.m3u8"}]})");
        CHECK(!notCh.isRch);
    }

    // 8. NWS message & RchClient command parsing + builders
    {
        std::string m1;
        std::vector<std::string> a1;
        CHECK(online::parseNwsMessage(R"({"method":"Connected","args":["conn_123"]})", m1, a1));
        CHECK(m1 == "Connected" && a1.size() == 1 && a1[0] == "\"conn_123\"");

        std::string m2;
        std::vector<std::string> a2;
        CHECK(online::parseNwsMessage(R"({"method":"RchRegistry","args":["1.2.3.4","conn_123","apk"]})", m2, a2));
        CHECK(m2 == "RchRegistry" && a2.size() == 3);

        // RchClient GET with headers + returnHeaders=false
        const std::string rchGet =
            R"({"method":"RchClient","args":["rch_1","https://api.example.com/embed/361",null,{"user-agent":"Mozilla/5.0","sec-ch-ua":"\"Chromium\";v=\"131\"","Origin":"https://kinokrad.my"},false]})";
        std::string m3;
        std::vector<std::string> a3;
        CHECK(online::parseNwsMessage(rchGet, m3, a3));
        CHECK(m3 == "RchClient");
        online::RchClientCommand cmd;
        CHECK(online::parseRchClientCommand(a3, cmd));
        CHECK(cmd.rchId == "rch_1");
        CHECK(cmd.url == "https://api.example.com/embed/361");
        CHECK(!cmd.hasData);
        CHECK(!cmd.returnHeaders);
        CHECK(cmd.headers.size() == 3);
        CHECK(cmd.headers[1].first == "sec-ch-ua");
        CHECK(cmd.headers[1].second == "\"Chromium\";v=\"131\"");

        // RchClient POST with data + returnHeaders=true
        const std::string rchPost =
            R"({"method":"RchClient","args":["rch_2","https://api.example.com/post","q=fight&x=1",null,true]})";
        std::string m4;
        std::vector<std::string> a4;
        CHECK(online::parseNwsMessage(rchPost, m4, a4));
        CHECK(online::parseRchClientCommand(a4, cmd));
        CHECK(cmd.rchId == "rch_2");
        CHECK(cmd.hasData && cmd.data == "q=fight&x=1");
        CHECK(cmd.headers.empty());
        CHECK(cmd.returnHeaders);

        std::string reg = online::buildRchRegistryMessage("rc.bwa.ad");
        CHECK(reg.find("\"method\":\"RchRegistry\"") != std::string::npos);
        CHECK(reg.find("\"host\":\"rc.bwa.ad\"") != std::string::npos);
        CHECK(reg.find("\"rchtype\":\"apk\"") != std::string::npos);

        std::string env = online::buildRchHeadersEnvelope(
            "hello \"world\"\nline2",
            { { "Content-Type", "text/html" }, { "X-Test", "1" } },
            "https://final.example/path?a=1");
        CHECK(env.find("\"body\":\"hello \\\"world\\\"\\nline2\"") != std::string::npos);
        CHECK(env.find("\"Content-Type\":\"text/html\"") != std::string::npos);
        CHECK(env.find("\"currentUrl\":\"https://final.example/path?a=1\"") != std::string::npos);
    }

    // 9. isSafeRchFetchUrl SSRF protection
    {
        CHECK(online::isSafeRchFetchUrl("https://api.vkvideo.ru/method/test", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://127.0.0.1:9118/admin", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://localhost/secret", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://192.168.1.1/", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://10.0.0.5:8080/", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://172.16.5.1/", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://169.254.169.254/latest", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("http://[::1]:8080/", "https://rc.bwa.ad"));
        CHECK(!online::isSafeRchFetchUrl("file:///etc/passwd", "https://rc.bwa.ad"));
        // LAN Lampac server may fetch local targets
        CHECK(online::isSafeRchFetchUrl("http://192.168.1.50:8080/api", "http://192.168.1.10:9118"));
    }

    // 10. RFC 6455 WebSocket upgrade + framing
    {
        std::string req = online::wsBuildUpgradeRequest("rc.bwa.ad", "/nws?id=abc&ver=1", "dGhlIHNhbXBsZSBub25jZQ==");
        CHECK(req.find("GET /nws?id=abc&ver=1 HTTP/1.1\r\n") == 0);
        CHECK(req.find("Upgrade: websocket\r\n") != std::string::npos);

        const uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
        std::string frame1 = online::wsEncodeFrame(0x01, "hello", mask);
        std::string longStr(300, 'A');
        std::string frame2 = online::wsEncodeFrame(0x01, longStr, mask);

        std::string rx = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n" + frame1 + frame2;
        bool ok = false;
        CHECK(online::wsParseUpgradeResponse(rx, ok));
        CHECK(ok);

        online::WsFrame outF;
        CHECK(online::wsTryDecodeFrame(rx, outF) == online::WsDecodeStatus::Frame);
        CHECK(outF.fin && outF.opcode == 0x01 && outF.payload == "hello");

        // Partial frame returns NeedMore
        std::string partial = frame2.substr(0, 10);
        CHECK(online::wsTryDecodeFrame(partial, outF) == online::WsDecodeStatus::NeedMore);

        CHECK(online::wsTryDecodeFrame(rx, outF) == online::WsDecodeStatus::Frame);
        CHECK(outF.fin && outF.opcode == 0x01 && outF.payload == longStr);
        CHECK(rx.empty());

        std::string pingFrame = online::wsEncodeFrame(0x09, "p", mask);
        CHECK(online::wsTryDecodeFrame(pingFrame, outF) == online::WsDecodeStatus::Frame);
        CHECK(outF.opcode == 0x09 && outF.payload == "p");
    }

    // 11. BWA redirect bootstrapper & blocked direct API detection
    {
        const std::string bwaRedirectJs = R"js(
(function() {
  'use strict';
  var hostrc = ["https://rc.bwa.ad/online.js?v23012026","https://rc.bwa.ad/sisi.js?v23012026"];
  Lampa.Utils.putScriptAsync(["https://rc.bwa.ad/online/js/lite/events", "https://rc.bwa.ad/sisi/js/lite/events"], function() {});
})();
)js";
        CHECK(online::extractLampacRedirectBase(bwaRedirectJs, "https://bwa.ad") == "https://rc.bwa.ad");
        CHECK(online::extractLampacRedirectBase(bwaRedirectJs, "https://rc.bwa.ad").empty());

        const std::string blockedJson =
            R"({"streams":[{"kind":"hls","quality":"1080p","voice":"Краденый источник","url":"https://api.bwa.ad/zp/k/v.m3u8"}]})";
        CHECK(online::isBlockedBwaEventsResponse(blockedJson));
        CHECK(!online::isBlockedBwaEventsResponse(R"([{"balanser":"veoveo","url":"/lite/veoveo"}])"));
    }

    // 12. Synthetic Kinopoisk IDs never leak into Lampac's TMDB `id=` param
    {
        online::LampacProvider lp("bwa", "BWA", "https://rc.bwa.ad/online.js", "");
        content::Item kpItem;
        kpItem.kind   = content::Kind::Movie;
        kpItem.kpId   = 301;
        kpItem.tmdbId = content::makeKpSyntheticId(301);
        kpItem.imdbId = "tt0133093";
        kpItem.title  = "Матрица";
        std::string q = lp.buildQueryUrl("/lite/events", kpItem, "", 0, 0);
        CHECK(q.find("kinopoisk_id=301") != std::string::npos);
        CHECK(q.find("id=1000000301") == std::string::npos);
    }

    std::printf("test_online: ALL PASSED\n");
    return 0;
}
