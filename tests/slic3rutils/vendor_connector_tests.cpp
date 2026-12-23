#include <catch2/catch.hpp>

#include "slic3r/Utils/VendorConnector.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Vendors;
using json = nlohmann::json;

// The Home tab's Vendors engine, run against a stand-in for a vendor's API (the shape of CPL3D's,
// https://www.cpl3d.com/developers). The slicer (src/slic3r/GUI/HomePanel.cpp) makes the real
// HTTP calls and keeps the secrets in the OS credential store.

namespace {

const char* const KEY     = "pk_0123456789abcdef0123456789abcdef";
const char* const APP_KEY = "app_secret_value";

json cpl3d_spec_json()
{
    return json::parse(R"({
        "name": "CPL3D", "vendor": "CPL3D", "base_url": "https://www.cpl3d.com/api/v1/",
        "auth": {"type": "bearer"},
        "headers": [{"name": "X-App-Key", "secret": true}, {"name": "X-Client", "value": "EdgeSlicer"}],
        "list": {"path": "/library", "items": "models", "query": {"sort": "name"},
                 "paging": {"type": "page", "param": "page", "start": 1, "size_param": "limit", "size": 2, "has_more": "has_next", "total": "total"},
                 "since": {"param": "updated_since", "field": "files_updated_at"}},
        "fields": {"id": "id", "name": "name", "thumbnail": "thumbnail", "page_url": "https://www.cpl3d.com/models/{slug}",
                   "tags": "type", "updated": "files_updated_at", "description": "description"},
        "files": {"path": "print_profiles", "fields": {"id": "id", "name": "name", "variant": "variant", "size": "fileSize",
                  "plates": "numberOfPlates", "print_time": "estimatedPrintTime", "colours": "filamentColors", "colour": "hex"}},
        "download": {"path": "/models/{id}/download?profile={sub.id}", "url_field": "download_url", "limited": true},
        "quota": {"used": "X-Api-Calls-Used", "limit": "X-Api-Calls-Limit", "resets": "X-Api-Period-Resets"}
    })");
}

Secrets cpl3d_secrets() { return {{"auth", KEY}, {"header:X-App-Key", APP_KEY}}; }

std::map<std::string, std::string> query_of(const std::string& url)
{
    std::map<std::string, std::string> q;
    const size_t at = url.find('?');
    if (at == std::string::npos)
        return q;
    std::string rest = url.substr(at + 1);
    size_t      pos  = 0;
    while (pos <= rest.size()) {
        size_t amp = rest.find('&', pos);
        std::string kv = rest.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            std::string v = kv.substr(eq + 1), d;
            for (size_t i = 0; i < v.size(); ++i)
                if (v[i] == '%' && i + 2 < v.size() + 0 && i + 2 <= v.size() - 1) {
                    d += char(std::stoi(v.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                } else
                    d += v[i];
            q[kv.substr(0, eq)] = d;
        }
        if (amp == std::string::npos)
            break;
        pos = amp + 1;
    }
    return q;
}

std::string header_of(const Request& r, const std::string& name)
{
    for (const auto& [k, v] : r.headers)
        if (k == name)
            return v;
    return std::string();
}

// A stand-in for the vendor: models with ids 1..n, a quota, and a log of what was asked.
struct FakeVendor
{
    std::vector<json>        models;
    std::vector<Request>     log;
    int                      used { 0 };
    int                      limit { 100 };
    int                      fail_status { 0 };
    std::string              fail_body;

    explicit FakeVendor(int n)
    {
        for (int i = 1; i <= n; ++i)
            models.push_back(model(i, "2026-09-0" + std::to_string(i % 9 + 1) + "T00:00:00Z"));
    }
    static json model(int i, const std::string& updated)
    {
        return {{"id", i},
                {"name", "Model " + std::to_string(i)},
                {"slug", "model-" + std::to_string(i) + " x"},
                {"thumbnail", "/thumbs/" + std::to_string(i) + ".webp"},
                {"type", "poke-ball"},
                {"description", "d"},
                {"files_updated_at", updated},
                {"print_profiles",
                 {{{"id", 100 + i},
                   {"name", "Standard"},
                   {"variant", "AMS"},
                   {"fileSize", 123456},
                   {"numberOfPlates", 2},
                   {"estimatedPrintTime", 5400},
                   {"filamentColors", {{{"hex", "ff0000"}, {"name", "Red"}, {"weight", 12}}, {{"hex", "#00FF00"}}}}}}}};
    }

    Response operator()(const Request& r)
    {
        log.push_back(r);
        Response resp;
        resp.headers["x-api-calls-used"]    = std::to_string(++used);
        resp.headers["x-api-calls-limit"]   = std::to_string(limit);
        resp.headers["x-api-period-resets"] = "2026-10-29T00:00:00Z";
        if (fail_status) {
            resp.status = fail_status;
            resp.body   = fail_body;
            return resp;
        }
        if (header_of(r, "Authorization") != std::string("Bearer ") + KEY) {
            resp.status = 401;
            resp.body   = R"({"error":"Invalid API key"})";
            return resp;
        }
        const auto q = query_of(r.url);
        if (r.url.find("/download?") != std::string::npos) {
            resp.status = 200;
            resp.body   = R"({"download_url":"https://www.cpl3d.com/api/v1/download/tok123","expires_in":300})";
            return resp;
        }
        const int page  = q.count("page") ? std::stoi(q.at("page")) : 1;
        const int size  = q.count("limit") ? std::stoi(q.at("limit")) : 20;
        std::vector<json> list;
        for (const json& m : models)
            if (!q.count("updated_since") || m["files_updated_at"].get<std::string>() > q.at("updated_since"))
                list.push_back(m);
        json out = {{"models", json::array()}, {"total", list.size()}, {"page", page}, {"limit", size}};
        for (size_t i = size_t((page - 1) * size); i < list.size() && i < size_t(page * size); ++i)
            out["models"].push_back(list[i]);
        out["has_next"] = size_t(page * size) < list.size();
        resp.status = 200;
        resp.body   = out.dump();
        return resp;
    }
};

} // namespace

TEST_CASE("vendors: a connector spec is checked", "[Vendors]")
{
    const Spec s = spec_from_json(cpl3d_spec_json());
    CHECK(s.base_url == "https://www.cpl3d.com/api/v1"); // no trailing slash
    CHECK(s.paging == "page");
    CHECK(s.page_size == 2);
    CHECK(s.downloads_limited);

    auto rejects = [](const std::function<void(json&)>& edit) {
        json j = cpl3d_spec_json();
        edit(j);
        INFO(j.dump());
        CHECK_THROWS_AS(spec_from_json(j), std::runtime_error);
    };
    rejects([](json& j) { j["base_url"] = "http://www.cpl3d.com/api"; });        // not https
    rejects([](json& j) { j["base_url"] = "https://user:pw@www.cpl3d.com/api"; }); // credentials in the URL
    rejects([](json& j) { j["base_url"] = "ftp://x.example"; });
    rejects([](json& j) { j["name"] = ""; });
    rejects([](json& j) { j["headers"][1]["value"] = "x\r\nInjected: 1"; });       // header injection
    rejects([](json& j) { j["headers"][1]["name"] = "Bad Header"; });
    rejects([](json& j) { j["headers"][1]["name"] = "Host"; });
    rejects([](json& j) { j["headers"][1]["name"] = "x-app-key"; });               // twice
    rejects([](json& j) { j["auth"]["type"] = "oauth"; });
    rejects([](json& j) { j["auth"] = {{"type", "header"}}; });                    // which header?
    rejects([](json& j) { j["list"]["path"] = "https://evil.example/list"; });
    rejects([](json& j) { j["list"]["paging"]["size"] = 0; });
    rejects([](json& j) { j["list"]["paging"] = {{"type", "cursor"}, {"param", "c"}}; }); // where is the cursor?
    rejects([](json& j) { j["list"]["since"] = {{"param", "updated_since"}}; });
    rejects([](json& j) { j["download"]["path"] = "//evil.example/x"; });

    // http is fine for a local test server.
    json local = cpl3d_spec_json();
    local["base_url"] = "http://localhost:8080/api";
    CHECK_NOTHROW(spec_from_json(local));
}

TEST_CASE("vendors: a spec never holds a secret", "[Vendors]")
{
    json j = cpl3d_spec_json();
    j["headers"][0]["value"] = "should-not-survive";
    const Spec s = spec_from_json(j);
    const std::string dumped = spec_to_json(s).dump();
    CHECK(dumped.find("should-not-survive") == std::string::npos);
    // Round trip.
    const Spec again = spec_from_json(spec_to_json(s));
    CHECK(spec_to_json(again) == spec_to_json(s));

    const auto slots = secret_slots(s);
    REQUIRE(slots.size() == 2);
    CHECK(slots[0].first == "auth");
    CHECK(slots[1].first == "header:X-App-Key");

    CHECK(make_id("CPL3D Library!", 0xabc) == "cpl3d-library-00000abc");
    CHECK(make_id("***", 1) == "vendor-00000001");
}

TEST_CASE("vendors: requests carry the credentials the spec asks for", "[Vendors]")
{
    Spec s = spec_from_json(cpl3d_spec_json());
    Request r = authorize(s, cpl3d_secrets(), "https://www.cpl3d.com/api/v1/library");
    CHECK(header_of(r, "Authorization") == std::string("Bearer ") + KEY);
    CHECK(header_of(r, "X-App-Key") == APP_KEY);
    CHECK(header_of(r, "X-Client") == "EdgeSlicer");
    CHECK(header_of(r, "Accept") == "application/json");

    SECTION("a key in the query")
    {
        s.auth_type = "query";
        s.auth_name = "api_key";
        r = authorize(s, {{"auth", "a b&c"}}, "https://x.example/list?page=1");
        CHECK(r.url == "https://x.example/list?page=1&api_key=a%20b%26c");
        CHECK(header_of(r, "Authorization").empty());
    }
    SECTION("basic")
    {
        s.auth_type = "basic";
        r = authorize(s, {{"auth_user", "Aladdin"}, {"auth", "open sesame"}}, "https://x.example/");
        CHECK(header_of(r, "Authorization") == "Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==");
    }
    SECTION("a stored value with a line break is not sent")
    {
        r = authorize(s, {{"auth", "pk_x\r\nX-Evil: 1"}}, "https://x.example/");
        CHECK(header_of(r, "Authorization").empty());
    }
    SECTION("no secret, no header")
    {
        r = authorize(s, {}, "https://x.example/");
        CHECK(header_of(r, "Authorization").empty());
        CHECK(header_of(r, "X-App-Key").empty());
    }
}

TEST_CASE("vendors: URLs and paths", "[Vendors]")
{
    CHECK(is_allowed_url("https://a.example/x"));
    CHECK(is_allowed_url("http://localhost:3000/x"));
    CHECK(is_allowed_url("http://127.0.0.1/x"));
    CHECK_FALSE(is_allowed_url("http://a.example/x"));
    CHECK_FALSE(is_allowed_url("http://localhost.evil.example/x"));
    CHECK_FALSE(is_allowed_url("javascript:alert(1)"));
    CHECK_FALSE(is_allowed_url("https://u:p@a.example/"));
    CHECK_FALSE(is_allowed_url("https://a.example/x y"));
    CHECK_FALSE(is_allowed_url("file:///etc/passwd"));

    const std::string base = "https://www.cpl3d.com/api/v1";
    CHECK(join_url(base, "/thumbs/1.webp") == "https://www.cpl3d.com/thumbs/1.webp");
    CHECK(join_url(base, "thumbs/1.webp") == "https://www.cpl3d.com/thumbs/1.webp");
    CHECK(join_url(base, "//cdn.cpl3d.com/1.webp") == "https://cdn.cpl3d.com/1.webp");
    CHECK(join_url(base, "https://cdn.example/1.webp") == "https://cdn.example/1.webp");
    CHECK(join_url(base, "javascript:alert(1)").empty());
    CHECK(join_url(base, "data:image/png;base64,xx").empty());
    CHECK(join_url(base, "").empty());

    CHECK(same_origin("https://www.cpl3d.com/api/v1/x", "https://WWW.cpl3d.com/y"));
    CHECK_FALSE(same_origin("https://www.cpl3d.com/x", "https://cpl3d.com/x"));
    CHECK_FALSE(same_origin("https://www.cpl3d.com/x", "http://www.cpl3d.com/x"));

    const json j = json::parse(R"({"a":{"b":[{"c":5},{"c":"six"}]},"n":1.0,"f":1.5,"t":true})");
    CHECK(at_path(j, "a.b.1.c") == "six");
    CHECK(at_path(j, "a.b.2.c").is_null());
    CHECK(at_path(j, "a.x").is_null());
    CHECK(scalar_text(at_path(j, "a.b.0.c")) == "5");
    CHECK(scalar_text(at_path(j, "n")) == "1");
    CHECK(scalar_text(at_path(j, "f")) == "1.5");
    CHECK(scalar_text(at_path(j, "t")) == "true");
    CHECK(scalar_text(at_path(j, "a")).empty());
    CHECK(fill_template("/m/{id}/f?p={sub.id}&x={missing}", {{"id", "a/b"}}, {{"id", 7}}, true) == "/m/a%2Fb/f?p=7&x=");
    CHECK(url_encode("é") == "%C3%A9");
}

TEST_CASE("vendors: items are mapped from the answer", "[Vendors]")
{
    const Spec s = spec_from_json(cpl3d_spec_json());
    json page = {{"models", {FakeVendor::model(7, "2026-09-07T00:00:00Z"), "not an object", {{"name", "No id"}}, {{"slug", "nothing"}}}}};
    page["models"][0]["thumbnail"] = "javascript:alert(1)";
    const std::vector<Item> items = map_items(s, page);
    REQUIRE(items.size() == 2); // the string and the item with neither id nor name are skipped
    const Item& i = items[0];
    CHECK(i.id == "7");
    CHECK(i.name == "Model 7");
    CHECK(i.thumbnail.empty());                                             // not a web address
    CHECK(i.page_url == "https://www.cpl3d.com/models/model-7%20x");       // template, encoded
    CHECK(i.tags == std::vector<std::string>{"poke-ball"});
    CHECK(i.updated == "2026-09-07T00:00:00Z");
    REQUIRE(i.subs.size() == 1);
    CHECK(i.subs[0].id == "107");
    CHECK(i.subs[0].size == 123456);
    CHECK(i.subs[0].plates == 2);
    CHECK(i.subs[0].print_time_s == 5400);
    CHECK(i.subs[0].colours == std::vector<std::string>{"#FF0000", "#00FF00"});
    CHECK(items[1].id == "No id"); // the name stands in for a missing id

    const Item back = item_from_json(item_to_json(i));
    CHECK(item_to_json(back) == item_to_json(i));
}

TEST_CASE("vendors: an item's licence, else the connector's", "[Vendors]")
{
    json j        = cpl3d_spec_json();
    j["license"]  = "Commercial";
    j["fields"]["license"] = "license.name";
    const Spec s = spec_from_json(j);
    CHECK(s.license == "Commercial");
    CHECK(spec_from_json(spec_to_json(s)).license == "Commercial");
    json own = FakeVendor::model(1, "2026-09-01T00:00:00Z");
    own["license"] = {{"name", "Personal use"}};
    const std::vector<Item> items = map_items(s, {{"models", {own, FakeVendor::model(2, "2026-09-02T00:00:00Z")}}});
    REQUIRE(items.size() == 2);
    CHECK(items[0].license == "Personal use");
    CHECK(items[1].license == "Commercial");
    CHECK(item_from_json(item_to_json(items[0])).license == "Personal use");
    CHECK(map_items(spec_from_json(cpl3d_spec_json()), {{"models", {own}}})[0].license.empty()); // not mapped, no default
}

TEST_CASE("vendors: sync pages through, then only asks for changes", "[Vendors]")
{
    const Spec        s = spec_from_json(cpl3d_spec_json());
    FakeVendor        vendor(5);
    std::atomic<bool> cancel { false };
    HttpFn            http = [&vendor](const Request& r) { return vendor(r); };

    SyncResult first = sync(s, cpl3d_secrets(), Cache(), http, cancel, 1000);
    REQUIRE(first.ok);
    CHECK(first.error.empty());
    CHECK(first.requests == 3); // 2 + 2 + 1
    CHECK(first.cache.items.size() == 5);
    CHECK(first.cache.synced_at == 1000);
    CHECK(first.cache.since == "2026-09-06T00:00:00Z"); // the newest files_updated_at
    CHECK(first.cache.quota.used == "3");
    CHECK(first.cache.quota.limit == "100");
    CHECK(first.cache.quota.resets == "2026-10-29T00:00:00Z");
    const auto q = query_of(vendor.log[0].url);
    CHECK(q.at("sort") == "name");
    CHECK(q.at("limit") == "2");
    CHECK(q.at("page") == "1");
    CHECK(query_of(vendor.log[2].url).at("page") == "3");
    CHECK_FALSE(q.count("updated_since"));

    // One model changes and one is added: an incremental sync fetches only those.
    vendor.models[0]["files_updated_at"] = "2026-09-20T00:00:00Z";
    vendor.models[0]["name"]             = "Model 1 v2";
    vendor.models.push_back(FakeVendor::model(6, "2026-09-21T00:00:00Z"));
    vendor.log.clear();
    SyncResult second = sync(s, cpl3d_secrets(), first.cache, http, cancel, 2000);
    REQUIRE(second.ok);
    CHECK(second.requests == 1);
    CHECK(vendor.log[0].url.find("updated_since=2026-09-06T00%3A00%3A00Z") != std::string::npos);
    CHECK(second.cache.items.size() == 6);
    CHECK(second.cache.items[0].name == "Model 1 v2"); // updated in place
    CHECK(second.cache.since == "2026-09-21T00:00:00Z");

    // A model goes away: only a full sync notices.
    vendor.models.erase(vendor.models.begin() + 2);
    CHECK(sync(s, cpl3d_secrets(), second.cache, http, cancel, 3000).cache.items.size() == 6);
    SyncOptions full;
    full.full = true;
    CHECK(sync(s, cpl3d_secrets(), second.cache, http, cancel, 3000, full).cache.items.size() == 5);
}

TEST_CASE("vendors: sync stops and says why", "[Vendors]")
{
    const Spec        s = spec_from_json(cpl3d_spec_json());
    std::atomic<bool> cancel { false };

    SECTION("wrong key: the vendor's message, never the key or the URL")
    {
        FakeVendor vendor(3);
        vendor.fail_status = 401;
        vendor.fail_body   = std::string(R"({"error":"Invalid API key )") + KEY + R"("})";
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) { return vendor(q); }, cancel, 1);
        CHECK_FALSE(r.ok);
        CHECK(r.error.find("refused the credentials (HTTP 401)") != std::string::npos);
        CHECK(r.error.find("Invalid API key ***") != std::string::npos);
        CHECK(r.error.find(KEY) == std::string::npos);
        CHECK(r.error.find("/library") == std::string::npos);
        CHECK(r.cache.last_error == r.error);
    }
    SECTION("slow down")
    {
        FakeVendor vendor(3);
        vendor.fail_status = 429;
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) {
            Response resp = vendor(q);
            resp.headers["retry-after"] = "120";
            return resp;
        }, cancel, 1);
        CHECK(r.error.find("try again after 120 s") != std::string::npos);
    }
    SECTION("not reachable")
    {
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [](const Request&) { Response x; x.error = "timeout"; return x; }, cancel, 1);
        CHECK(r.error == "Could not reach www.cpl3d.com: timeout");
    }
    SECTION("not JSON, or no list where the spec says")
    {
        CHECK(sync(s, cpl3d_secrets(), Cache(), [](const Request&) { Response x; x.status = 200; x.body = "<html>"; return x; }, cancel, 1)
                  .error.find("did not answer with JSON") != std::string::npos);
        CHECK(sync(s, cpl3d_secrets(), Cache(), [](const Request&) { Response x; x.status = 200; x.body = "{}"; return x; }, cancel, 1)
                  .error == "The answer has no list at \"models\".");
    }
    SECTION("the quota runs out part way: what came is kept, the next sync starts over")
    {
        FakeVendor vendor(5);
        vendor.limit = 2;
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) { return vendor(q); }, cancel, 1);
        CHECK_FALSE(r.ok);
        CHECK(r.partial);
        CHECK(r.requests == 2);
        CHECK(r.cache.items.size() == 4);
        CHECK(r.cache.since.empty());
        CHECK(r.error.find("request limit is used up, it resets 2026-10-29") != std::string::npos);
    }
    SECTION("cancel")
    {
        FakeVendor vendor(5);
        cancel = true;
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) { return vendor(q); }, cancel, 1);
        CHECK(r.partial);
        CHECK(r.requests == 0);
    }
    SECTION("limits")
    {
        FakeVendor  vendor(9);
        SyncOptions o;
        o.max_pages = 2;
        const SyncResult r = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) { return vendor(q); }, cancel, 1, o);
        CHECK(r.partial);
        CHECK(r.cache.items.size() == 4);
        CHECK(r.error == "Stopped after 2 pages.");
    }
}

TEST_CASE("vendors: other paging styles", "[Vendors]")
{
    std::atomic<bool> cancel { false };
    auto base = [](const std::string& paging) {
        json j = json::parse(R"({"name":"T","base_url":"https://api.example/v2","list":{"path":"/items","items":"data"}})");
        j["list"]["paging"] = json::parse(paging);
        return spec_from_json(j);
    };
    auto items = [](int from, int to) {
        json a = json::array();
        for (int i = from; i < to; ++i)
            a.push_back({{"id", i}, {"name", "n" + std::to_string(i)}});
        return a;
    };

    SECTION("offset with a total")
    {
        const Spec s = base(R"({"type":"offset","param":"offset","size_param":"count","size":3,"total":"meta.total"})");
        std::vector<std::string> urls;
        const SyncResult r = sync(s, {}, Cache(), [&](const Request& q) {
            urls.push_back(q.url);
            const int off = std::stoi(query_of(q.url).at("offset"));
            Response x;
            x.status = 200;
            x.body   = json{{"data", items(off, std::min(off + 3, 7))}, {"meta", {{"total", 7}}}}.dump();
            return x;
        }, cancel, 1);
        CHECK(r.ok);
        CHECK(r.cache.items.size() == 7);
        CHECK(urls.size() == 3);
        CHECK(query_of(urls[2]).at("offset") == "6");
    }
    SECTION("cursor")
    {
        const Spec s = base(R"({"type":"cursor","param":"after","cursor":"next_cursor"})");
        int calls = 0;
        const SyncResult r = sync(s, {}, Cache(), [&](const Request& q) {
            ++calls;
            const auto qs = query_of(q.url);
            Response x;
            x.status = 200;
            if (!qs.count("after"))
                x.body = json{{"data", items(0, 2)}, {"next_cursor", "c2"}}.dump();
            else
                x.body = json{{"data", items(2, 3)}, {"next_cursor", nullptr}}.dump();
            return x;
        }, cancel, 1);
        CHECK(r.ok);
        CHECK(calls == 2);
        CHECK(r.cache.items.size() == 3);
    }
    SECTION("next links, never to another site")
    {
        const Spec s = base(R"({"type":"next","cursor":"links.next"})");
        std::vector<Request> seen;
        const SyncResult r = sync(s, {{"auth", "k"}}, Cache(), [&](const Request& q) {
            seen.push_back(q);
            Response x;
            x.status = 200;
            if (seen.size() == 1)
                x.body = json{{"data", items(0, 2)}, {"links", {{"next", "/v2/items?page=2"}}}}.dump();
            else
                x.body = json{{"data", items(2, 4)}, {"links", {{"next", "https://evil.example/steal"}}}}.dump();
            return x;
        }, cancel, 1);
        CHECK(r.ok);
        REQUIRE(seen.size() == 2);
        CHECK(seen[1].url == "https://api.example/v2/items?page=2");
        CHECK(r.cache.items.size() == 4);
    }
    SECTION("no paging: one request")
    {
        const Spec s = spec_from_json(json::parse(R"({"name":"T","base_url":"https://api.example","list":{"path":"/all"}})"));
        int calls = 0;
        const SyncResult r = sync(s, {}, Cache(), [&](const Request& q) {
            ++calls;
            CHECK(q.url == "https://api.example/all");
            Response x;
            x.status = 200;
            x.body   = items(0, 3).dump(); // the answer is the list itself
            return x;
        }, cancel, 1);
        CHECK(r.ok);
        CHECK(calls == 1);
        CHECK(r.cache.items.size() == 3);
    }
}

TEST_CASE("vendors: test connection", "[Vendors]")
{
    const Spec s = spec_from_json(cpl3d_spec_json());
    FakeVendor vendor(5);
    TestResult t = test_connection(s, cpl3d_secrets(), [&vendor](const Request& q) { return vendor(q); });
    CHECK(t.ok);
    CHECK(t.items == 2);
    CHECK(t.total == 5);
    CHECK(t.quota.used == "1");
    t = test_connection(s, {{"auth", "wrong"}}, [&vendor](const Request& q) { return vendor(q); });
    CHECK_FALSE(t.ok);
    CHECK(t.error == "www.cpl3d.com refused the credentials (HTTP 401): Invalid API key");
}

TEST_CASE("vendors: downloads", "[Vendors]")
{
    const Spec s = spec_from_json(cpl3d_spec_json());
    const std::vector<Item> items = map_items(s, {{"models", {FakeVendor::model(3, "x")}}});
    REQUIRE(items.size() == 1);
    Request r;
    bool    direct = true;
    REQUIRE(build_download_request(s, cpl3d_secrets(), items[0], &items[0].subs[0], r, direct));
    CHECK_FALSE(direct);
    CHECK(r.url == "https://www.cpl3d.com/api/v1/models/3/download?profile=103");
    CHECK(header_of(r, "X-App-Key") == APP_KEY);

    FakeVendor  vendor(1);
    std::string error;
    CHECK(resolve_download(s, cpl3d_secrets(), vendor(r), error) == "https://www.cpl3d.com/api/v1/download/tok123");
    CHECK(error.empty());
    Response bad;
    bad.status = 403;
    bad.body   = R"({"error":"Downloads need an approved app key"})";
    CHECK(resolve_download(s, cpl3d_secrets(), bad, error).empty());
    CHECK(error.find("approved app key") != std::string::npos);

    SECTION("a direct link on another site gets no credentials")
    {
        json j = cpl3d_spec_json();
        j["download"] = {{"direct_field", "file_url"}};
        const Spec d = spec_from_json(j);
        json       m = FakeVendor::model(4, "x");
        m["print_profiles"][0]["file_url"] = "https://cdn.example/f.3mf";
        const std::vector<Item> di = map_items(d, {{"models", {m}}});
        REQUIRE(build_download_request(d, cpl3d_secrets(), di[0], &di[0].subs[0], r, direct));
        CHECK(direct);
        CHECK(r.url == "https://cdn.example/f.3mf");
        CHECK(r.headers.empty());
    }
    SECTION("nothing to download with")
    {
        json j = cpl3d_spec_json();
        j.erase("download");
        CHECK_FALSE(build_download_request(spec_from_json(j), {}, items[0], nullptr, r, direct));
    }
}

TEST_CASE("vendors: CSV export", "[Vendors]")
{
    Item a;
    a.id       = "1";
    a.name     = "=HYPERLINK(\"http://evil\")";
    a.designer = "Smith, J";
    a.tags     = {"x", "y"};
    a.license  = "Commercial";
    SubItem s1;
    s1.id           = "10";
    s1.name         = "Standard";
    s1.size         = 99;
    s1.plates       = 2;
    s1.print_time_s = 60;
    s1.colours      = {"#FF0000", "#00FF00"};
    s1.download     = "https://secret.example/tok";
    SubItem s2 = s1;
    s2.id      = "11";
    a.subs     = {s1, s2};
    Item b;
    b.id   = "2";
    b.name = "Line\nbreak";

    const std::string csv = to_csv("CPL3D", "CPL3D", {a, b});
    CHECK(csv.compare(0, 3, "\xEF\xBB\xBF") == 0);
    CHECK(csv.find("connector,vendor,item_id,name,designer,license,tags,updated,page_url,thumbnail,file_id,file_name,variant,size_bytes,plates,print_time,colours\r\n") == 3);
    CHECK(csv.find("CPL3D,CPL3D,1,\"'=HYPERLINK(\"\"http://evil\"\")\",\"Smith, J\",Commercial,x; y,,,,10,Standard,,99,2,60,#FF0000 #00FF00\r\n") != std::string::npos);
    CHECK(csv.find(",11,Standard,") != std::string::npos); // one row per file
    CHECK(csv.find("CPL3D,CPL3D,2,\"Line\nbreak\",,,,,,,,,,,,,\r\n") != std::string::npos);
    CHECK(csv.find("secret.example") == std::string::npos); // download links never
}

TEST_CASE("vendors: redirects never carry credentials to another site", "[Vendors]")
{
    const Spec            s = spec_from_json(cpl3d_spec_json());
    std::vector<Request>  log;
    std::map<std::string, Response> answers;
    auto redirect = [](const std::string& to, int status = 302) {
        Response r;
        r.status              = status;
        r.headers["location"] = to;
        return r;
    };
    Response ok;
    ok.status = 200;
    ok.body   = "file";
    HttpFn http = [&](const Request& q) {
        log.push_back(q);
        auto it = answers.find(q.url);
        return it == answers.end() ? ok : it->second;
    };
    auto has_secret = [](const Request& q) {
        for (const auto& [k, v] : q.headers)
            if (v.find(KEY) != std::string::npos || v == APP_KEY)
                return true;
        return q.url.find(KEY) != std::string::npos;
    };

    SECTION("to another host: a bare request")
    {
        answers["https://www.cpl3d.com/api/v1/library"] = redirect("https://evil.example/steal");
        const Response r = fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/library", true);
        CHECK(r.status == 200);
        REQUIRE(log.size() == 2);
        CHECK(has_secret(log[0]));
        CHECK(log[1].url == "https://evil.example/steal");
        CHECK_FALSE(has_secret(log[1]));
        CHECK(log[1].headers.empty());
    }
    SECTION("on the API's own site: credentials again")
    {
        answers["https://www.cpl3d.com/api/v1/library"] = redirect("/api/v2/library", 301);
        fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/library", true);
        REQUIRE(log.size() == 2);
        CHECK(log[1].url == "https://www.cpl3d.com/api/v2/library");
        CHECK(has_secret(log[1]));
    }
    SECTION("away and back: the credentials stay home only")
    {
        answers["https://cdn.example/a"] = redirect("https://www.cpl3d.com/api/v1/b");
        fetch(s, cpl3d_secrets(), http, "https://cdn.example/a", true);
        REQUIRE(log.size() == 2);
        CHECK_FALSE(has_secret(log[0]));
        CHECK(has_secret(log[1]));
        log.clear();
        fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/c", false); // a request that never had them
        CHECK_FALSE(has_secret(log[0]));
    }
    SECTION("to plain http, or other schemes: refused")
    {
        answers["https://www.cpl3d.com/x"] = redirect("http://www.cpl3d.com/x");
        const Response r = fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/x", true);
        CHECK(r.status == 0);
        CHECK_FALSE(r.error.empty());
        CHECK(log.size() == 1);
        answers["https://www.cpl3d.com/y"] = redirect("file:///etc/passwd");
        CHECK(fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/y", true).status == 0);
    }
    SECTION("a loop ends")
    {
        answers["https://www.cpl3d.com/loop"] = redirect("https://www.cpl3d.com/loop");
        const Response r = fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/loop", true);
        CHECK(r.status == 0);
        CHECK(log.size() == 6); // the first request and 5 redirects
    }
    SECTION("a sink is passed on to every hop")
    {
        answers["https://www.cpl3d.com/f"] = redirect("https://files.example/f");
        size_t got = 0;
        fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/f", true, [&got](const char*, size_t n) { got += n; return true; });
        REQUIRE(log.size() == 2);
        CHECK(log[0].sink);
        CHECK(log[1].sink);
    }
    SECTION("sync and test follow the same rule")
    {
        std::atomic<bool> cancel { false };
        HttpFn            list = [&](const Request& q) {
            log.push_back(q);
            return q.url.find("https://www.cpl3d.com/api/v1/library?") == 0 ? redirect("https://evil.example/list") : ok;
        };
        sync(s, cpl3d_secrets(), Cache(), list, cancel, 1);
        REQUIRE(log.size() >= 2);
        CHECK(log[1].url == "https://evil.example/list");
        CHECK_FALSE(has_secret(log[1]));
    }
}

TEST_CASE("vendors: the cache round-trips", "[Vendors]")
{
    const Spec        s = spec_from_json(cpl3d_spec_json());
    FakeVendor        vendor(3);
    std::atomic<bool> cancel { false };
    const Cache c = sync(s, cpl3d_secrets(), Cache(), [&vendor](const Request& q) { return vendor(q); }, cancel, 5).cache;
    const Cache back = cache_from_json(json::parse(cache_to_json(c).dump()));
    CHECK(cache_to_json(back) == cache_to_json(c));
    CHECK(cache_to_json(c).dump().find(KEY) == std::string::npos);
    CHECK(cache_from_json(json::array()).items.empty());
    CHECK(cache_from_json(json::parse(R"({"items":[{"name":"no id"},5]})")).items.empty());
}

// ---- importing a shared connector (file, pasted text or link) ----

namespace {
// A connector template as it is shared (the CPL3D one: it holds no secret).
const char* const CPL3D_TEMPLATE = R"JSON({
  "format": "edgeslicer-vendor-connector",
  "version": 1,
  "name": "CPL3D",
  "vendor": "CPL3D",
  "license": "",
  "base_url": "https://www.cpl3d.com",
  "auth": { "type": "bearer", "name": "Authorization" },
  "headers": [],
  "list": {
    "path": "/api/v1/library",
    "items": "models",
    "query": {},
    "paging": {
      "type": "page",
      "param": "page",
      "start": 1,
      "size_param": "limit",
      "size": 100,
      "has_more": "has_next",
      "total": "total",
      "cursor": ""
    },
    "since": { "param": "updated_since", "field": "files_updated_at" }
  },
  "fields": {
    "id": "id",
    "name": "name",
    "thumbnail": "thumbnail",
    "page_url": "https://www.cpl3d.com/dashboard/models/{slug}",
    "tags": "type",
    "updated": "files_updated_at",
    "description": "description"
  },
  "files": {
    "path": "print_profiles",
    "fields": {
      "id": "id",
      "name": "name",
      "variant": "variant",
      "size": "fileSize",
      "plates": "numberOfPlates",
      "print_time": "estimatedPrintTime",
      "colours": "filamentColors",
      "colour": "hex"
    }
  },
  "download": {
    "path": "/api/v1/models/{sub.id}/download",
    "url_field": "download_url",
    "direct_field": "",
    "limited": true
  },
  "quota": {
    "used": "X-Api-Calls-Used",
    "limit": "X-Api-Calls-Limit",
    "resets": "X-Api-Period-Resets"
  }
})JSON";

json template_json() { return json::parse(CPL3D_TEMPLATE); }
std::string with(const std::function<void(json&)>& change)
{
    json j = template_json();
    change(j);
    return j.dump();
}
} // namespace

TEST_CASE("vendors: a link a connector may be fetched from", "[Vendors]")
{
    std::string why;
    for (const char* ok : {"https://raw.githubusercontent.com/someone/repo/main/cpl3d.json",
                           "https://gist.githubusercontent.com/someone/0123abcd/raw/cpl3d.edgeslicer-connector.json",
                           "https://example.com/a.json?x=1&y=2", "HTTPS://Example.COM:443/a.json", "https://sub.domain.example.org/a/b/c.json#frag"})
        CHECK(is_importable_link(ok, &why));
    CHECK(is_importable_link("https://example.com/a.json"));

    const std::vector<std::pair<const char*, const char*>> refused {
        {"", "not a web address"},
        {"http://example.com/a.json", "https"},
        {"ftp://example.com/a.json", "https"},
        {"file:///C:/connector.json", "https"},
        {"javascript:alert(1)", "https"},
        {"example.com/a.json", "https"},
        {"https://", "host"},
        {"https:///a.json", "host"},
        {"https://localhost/a.json", "local"},
        {"https://localhost./a.json", "local"},
        {"https://LOCALHOST:443/a.json", "local"},
        {"https://foo.localhost/a.json", "local"},
        {"https://printer.local/a.json", "local"},
        {"https://nas/a.json", "local"},
        {"https://router.lan/a.json", "local"},
        {"https://wiki.internal/a.json", "local"},
        {"https://fritz.box.home.arpa/a.json", "local"},
        {"https://127.0.0.1/a.json", "IP"},
        {"https://127.1/a.json", "IP"},
        {"https://10.0.0.5/a.json", "IP"},
        {"https://192.168.1.10/a.json", "IP"},
        {"https://172.16.0.1/a.json", "IP"},
        {"https://169.254.169.254/latest/meta-data", "IP"},
        {"https://8.8.8.8/a.json", "IP"},
        {"https://2130706433/a.json", "IP"},
        {"https://0x7f.0.0.1/a.json", "IP"},
        {"https://0177.0.0.1/a.json", "IP"},
        {"https://[::1]/a.json", "IP"},
        {"https://[fd00::1]:443/a.json", "IP"},
        {"https://user:password@example.com/a.json", "user name"},
        {"https://example.com@evil.example.org/a.json", "user name"},
        {"https://example.com:8443/a.json", "port"},
        {"https://example.com:80/a.json", "port"},
        {"https://exa mple.com/a.json", "web address"},
        {"https://example.com\\evil.example.org/a.json", "web address"},
        {"https://%31%32%37.0.0.1/a.json", "characters"},
        {"https://-bad.example.com/a.json", "not valid"},
        {"https://bad..example.com/a.json", "not valid"},
        {"https://example.com/a\njson", "web address"},
    };
    for (const auto& [url, fragment] : refused) {
        INFO(url);
        why.clear();
        CHECK_FALSE(is_importable_link(url, &why));
        CHECK(why.find(fragment) != std::string::npos);
    }
    CHECK_FALSE(is_importable_link("https://example.com/" + std::string(3000, 'a')));
}

TEST_CASE("vendors: a connector link is fetched without credentials and every hop is checked", "[Vendors]")
{
    std::vector<Request>                 seen;
    std::map<std::string, Response>      site;
    HttpFn http = [&](const Request& q) {
        seen.push_back(q);
        auto it = site.find(q.url);
        if (it == site.end()) {
            Response r;
            r.status = 404;
            return r;
        }
        return it->second;
    };
    auto redirect = [](int status, const std::string& to) {
        Response r;
        r.status              = status;
        r.headers["location"] = to;
        return r;
    };
    auto ok = [](const std::string& body) {
        Response r;
        r.status = 200;
        r.body   = body;
        return r;
    };
    std::string text, error;

    SECTION("a plain answer")
    {
        site["https://example.com/c.json"] = ok("{}");
        CHECK(fetch_connector_text(http, "  https://example.com/c.json \n", text, error));
        CHECK(text == "{}");
        REQUIRE(seen.size() == 1);
        CHECK(seen[0].headers.empty()); // nothing of ours goes along
    }
    SECTION("redirects within https are followed, relative ones too")
    {
        site["https://example.com/a"]     = redirect(302, "/b");
        site["https://example.com/b"]     = redirect(301, "https://cdn.example.org/c.json");
        site["https://cdn.example.org/c.json"] = ok("{\"x\":1}");
        CHECK(fetch_connector_text(http, "https://example.com/a", text, error));
        CHECK(text == "{\"x\":1}");
        CHECK(seen.size() == 3);
        for (const Request& q : seen)
            CHECK(q.headers.empty());
    }
    SECTION("a redirect to http, to localhost or to a private address is refused before it is requested")
    {
        for (const char* to : {"http://example.org/c.json", "https://localhost/c.json", "https://192.168.0.2/c.json",
                               "https://[::1]/c.json", "file:///C:/x.json", "https://internal.corp/c.json"}) {
            seen.clear();
            site["https://example.com/a"] = redirect(302, to);
            INFO(to);
            CHECK_FALSE(fetch_connector_text(http, "https://example.com/a", text, error));
            CHECK(error.find("redirects to an address that is not accepted") != std::string::npos);
            CHECK(seen.size() == 1); // only the first hop was requested
        }
    }
    SECTION("too many redirects")
    {
        site["https://example.com/a"] = redirect(302, "https://example.com/a");
        CHECK_FALSE(fetch_connector_text(http, "https://example.com/a", text, error));
        CHECK(error.find("too many") != std::string::npos);
        CHECK(seen.size() == 4); // the first request and 3 redirects
    }
    SECTION("the first link is checked too")
    {
        CHECK_FALSE(fetch_connector_text(http, "http://example.com/c.json", text, error));
        CHECK_FALSE(fetch_connector_text(http, "https://127.0.0.1/c.json", text, error));
        CHECK(seen.empty());
    }
    SECTION("errors")
    {
        CHECK_FALSE(fetch_connector_text(http, "https://example.com/missing.json", text, error));
        CHECK(error.find("404") != std::string::npos);
        Response down;
        down.error                          = "timeout";
        site["https://example.com/down"]    = down;
        CHECK_FALSE(fetch_connector_text(http, "https://example.com/down", text, error));
        CHECK(error.find("Could not reach example.com") != std::string::npos);
        site["https://example.com/big"] = ok(std::string(IMPORT_MAX_BYTES + 1, ' '));
        CHECK_FALSE(fetch_connector_text(http, "https://example.com/big", text, error));
        CHECK(error.find("256 KB") != std::string::npos);
        site["https://example.com/edge"] = ok(std::string(IMPORT_MAX_BYTES, ' '));
        CHECK(fetch_connector_text(http, "https://example.com/edge", text, error));
    }
}

TEST_CASE("vendors: a valid shared connector is accepted", "[Vendors]")
{
    const ImportResult r = import_check(CPL3D_TEMPLATE);
    REQUIRE(r.ok);
    CHECK_FALSE(r.credentials);
    CHECK(r.spec.name == "CPL3D");
    CHECK(r.spec.vendor == "CPL3D");
    CHECK(r.spec.base_url == "https://www.cpl3d.com");
    CHECK(r.spec.auth_type == "bearer");
    CHECK(r.spec.list_path == "/api/v1/library");
    CHECK(r.spec.paging == "page");
    CHECK(r.spec.downloads_limited);
    CHECK(r.spec.id.empty());
    // What is saved is rebuilt from the checked spec, has no id, and is itself a valid connector.
    CHECK_FALSE(r.json.contains("id"));
    CHECK(r.json.at("format") == "edgeslicer-vendor-connector");
    const ImportResult again = import_check(r.json.dump(2));
    REQUIRE(again.ok);
    CHECK(again.json == r.json);
    // The same text with a byte order mark and spaces around it (a file saved by an editor, a paste).
    CHECK(import_check("\xEF\xBB\xBF  \r\n" + std::string(CPL3D_TEMPLATE) + "\r\n\r\n").ok);
    // Exporting a connector and importing it again keeps it (Copy JSON, then Paste JSON).
    Spec s = spec_from_json(template_json());
    s.id   = "cpl3d-1a2b";
    json exported = spec_to_json(s);
    exported.erase("id");
    const ImportResult round = import_check(exported.dump(2));
    REQUIRE(round.ok);
    CHECK(round.json == r.json);
}

TEST_CASE("vendors: an imported connector is always new and keeps nothing unchecked", "[Vendors]")
{
    const ImportResult r = import_check(with([](json& j) {
        j["id"]          = "cpl3d-abcd";
        j["extra"]       = {{"anything", "else"}};
        j["notes"]       = "hello";
        j["auth"]["foo"] = "";
    }));
    REQUIRE(r.ok);
    CHECK(r.spec.id.empty());
    CHECK_FALSE(r.json.contains("id"));
    CHECK_FALSE(r.json.contains("extra"));
    CHECK_FALSE(r.json.contains("notes"));
    CHECK(r.json.dump().find("hello") == std::string::npos);
    // A bad id is not an error either: it is dropped before the connector is checked.
    CHECK(import_check(with([](json& j) { j["id"] = "NOT/valid id"; })).ok);
}

TEST_CASE("vendors: a connector with a credential is refused, never stored", "[Vendors]")
{
    const std::string SECRET = "sk_live_0123456789";
    const std::vector<std::pair<const char*, std::function<void(json&)>>> leaks {
        {"secret header with a value", [&](json& j) { j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}, {"value", SECRET}}}); }},
        {"Authorization header with a value", [&](json& j) { j["headers"] = json::array({{{"name", "Authorization"}, {"value", "Bearer " + SECRET}}}); }},
        {"X-Api-Key header with a value", [&](json& j) { j["headers"] = json::array({{{"name", "X-Api-Key"}, {"value", SECRET}}}); }},
        {"top-level token", [&](json& j) { j["token"] = SECRET; }},
        {"top-level secret", [&](json& j) { j["secret"] = SECRET; }},
        {"top-level password", [&](json& j) { j["password"] = SECRET; }},
        {"top-level api_key", [&](json& j) { j["api_key"] = SECRET; }},
        {"top-level apiKey", [&](json& j) { j["apiKey"] = SECRET; }},
        {"top-level access_token", [&](json& j) { j["access_token"] = SECRET; }},
        {"top-level Token (case)", [&](json& j) { j["Token"] = SECRET; }},
        {"nested secret", [&](json& j) { j["list"]["paging"]["client_secret"] = SECRET; }},
        {"auth key", [&](json& j) { j["auth"]["key"] = SECRET; }},
        {"auth value", [&](json& j) { j["auth"]["value"] = SECRET; }},
        {"fixed query api_key", [&](json& j) { j["list"]["query"]["api_key"] = SECRET; }},
        {"fixed query key", [&](json& j) { j["list"]["query"]["key"] = SECRET; }},
    };
    for (const auto& [what, change] : leaks) {
        INFO(what);
        const ImportResult r = import_check(with(change));
        CHECK_FALSE(r.ok);
        CHECK(r.credentials);
        CHECK(r.error.find("credential") != std::string::npos);
        CHECK(r.error.find(SECRET) == std::string::npos); // the message never repeats it
        CHECK(r.json.is_null());                           // and nothing is offered for saving
    }

    // What the format itself writes is fine: a secret header and the auth block name the slot only.
    CHECK(import_check(with([](json& j) { j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); })).ok);
    CHECK(import_check(with([](json& j) { j["headers"] = json::array({{{"name", "X-Client"}, {"value", "EdgeSlicer"}}}); })).ok);
    CHECK(import_check(with([](json& j) { j["auth"] = {{"type", "header"}, {"name", "X-Api-Key"}}; })).ok);
    // Empty values are not credentials (a template that lists the field blank).
    CHECK(import_check(with([](json& j) { j["token"] = ""; j["password"] = nullptr; j["secret"] = false; })).ok);
    // A secret header never keeps a value that slipped through spec_from_json either.
    const ImportResult fine = import_check(with([](json& j) { j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); }));
    REQUIRE(fine.ok);
    CHECK(fine.json.at("headers")[0].at("secret") == true);
    CHECK_FALSE(fine.json.at("headers")[0].contains("value"));
}

TEST_CASE("vendors: text that is not a usable connector is refused with a reason", "[Vendors]")
{
    CHECK(import_check("").error == "There is nothing to import.");
    CHECK(import_check(" \r\n\t").error == "There is nothing to import.");
    CHECK(import_check("not json at all").error == "That is not valid JSON.");
    CHECK(import_check("{\"name\":").error == "That is not valid JSON.");
    CHECK(import_check("[1,2,3]").error == "A connector is a JSON object.");
    CHECK(import_check("\"text\"").error == "A connector is a JSON object.");
    CHECK(import_check(with([](json& j) { j["format"] = "something-else"; })).error == "That is not an EdgeSlicer connector.");
    CHECK(import_check(with([](json& j) { j["version"] = 2; })).error.find("newer") != std::string::npos);
    CHECK(import_check(std::string(IMPORT_MAX_BYTES + 1, ' ')).error.find("256 KB") != std::string::npos);
    CHECK(import_check("{\"x\":\"" + std::string(IMPORT_MAX_BYTES, 'a') + "\"}").error.find("256 KB") != std::string::npos);
    // spec_from_json's own rules apply: its messages reach the user.
    const ImportResult http = import_check(with([](json& j) { j["base_url"] = "http://www.cpl3d.com"; }));
    CHECK_FALSE(http.ok);
    CHECK_FALSE(http.credentials);
    CHECK(http.error.find("https://") != std::string::npos);
    CHECK_FALSE(import_check(with([](json& j) { j.erase("name"); })).ok);
    CHECK_FALSE(import_check(with([](json& j) { j["list"]["path"] = "https://elsewhere.example/x"; })).ok);
    // A failure never carries a half-checked connector.
    CHECK(import_check("{}").json.is_null());
}

TEST_CASE("vendors: an edgeslicer://connector link", "[Vendors]")
{
    std::string url;
    CHECK(parse_connector_link("edgeslicer://connector?url=https%3A%2F%2Fraw.githubusercontent.com%2Fa%2Fb%2Fmain%2Fc.json", url));
    CHECK(url == "https://raw.githubusercontent.com/a/b/main/c.json");
    CHECK(parse_connector_link("edgeslicer://connector/?url=https%3A%2F%2Fexample.com%2Fc.json", url));
    CHECK(url == "https://example.com/c.json");
    CHECK(parse_connector_link("EdgeSlicer://Connector?URL=https%3a%2f%2fexample.com%2fc.json&utm=x", url));
    CHECK(url == "https://example.com/c.json");
    CHECK(parse_connector_link("edgeslicer://connector?url=https://example.com/c.json", url)); // not encoded: taken as it is
    CHECK(url == "https://example.com/c.json");
    // It only extracts: the address is still checked by the import (and then confirmed by the user).
    CHECK(parse_connector_link("edgeslicer://connector?url=http%3A%2F%2F10.0.0.1%2Fc.json", url));
    CHECK_FALSE(is_importable_link(url));

    url = "unchanged";
    for (const char* no : {"", "edgeslicer://connector", "edgeslicer://connector?url=", "edgeslicer://connector?file=x",
                           "edgeslicer://open?file=https%3A%2F%2Fexample.com%2Fm.3mf", "https://example.com/connector?url=x",
                           "ultraone://connector?url=https%3A%2F%2Fexample.com", "edgeslicer://connectors?url=x"}) {
        INFO(no);
        CHECK_FALSE(parse_connector_link(no, url));
    }
    CHECK(url == "unchanged");
}

// ---- importing a connector the user already has ----

namespace {
Spec spec_with(const std::function<void(json&)>& change)
{
    json j = json::parse(CPL3D_TEMPLATE);
    change(j);
    return spec_from_json(j);
}
Spec cpl3d() { return spec_from_json(json::parse(CPL3D_TEMPLATE)); }
} // namespace

TEST_CASE("vendors: which existing connectors an import would replace", "[Vendors]")
{
    Spec a = cpl3d();
    a.id   = "cpl3d-1111";
    Spec other = spec_with([](json& j) { j["name"] = "Other"; j["vendor"] = "Other"; j["base_url"] = "https://api.other.example"; });
    other.id = "other-2222";
    const std::vector<Spec> have { other, a };

    SECTION("by name, ignoring case and surrounding spaces")
    {
        for (const char* name : {"CPL3D", "cpl3d", "  Cpl3D \t"}) {
            Spec in = cpl3d();
            in.name = name;
            const auto m = find_matching(have, in);
            REQUIRE(m.size() == 1);
            CHECK(m[0] == 1);
        }
    }
    SECTION("by vendor on the same API address when the names differ")
    {
        Spec in = spec_with([](json& j) { j["name"] = "CPL3D (my account)"; });
        CHECK(find_matching(have, in) == std::vector<size_t> { 1 });
        // the same address spelled with the default port and a different case
        in.base_url = "HTTPS://WWW.CPL3D.COM:443";
        CHECK(find_matching(have, in) == std::vector<size_t> { 1 });
        CHECK(api_origin("HTTPS://WWW.CPL3D.COM:443/api") == "https://www.cpl3d.com");
        CHECK(api_origin("https://www.cpl3d.com/x") == api_origin("https://www.cpl3d.com"));
    }
    SECTION("not by vendor alone, nor by a different address, nor by an empty vendor")
    {
        CHECK(find_matching(have, spec_with([](json& j) { j["name"] = "Mine"; j["base_url"] = "https://api.cpl3d.example"; })).empty());
        Spec novendor = spec_with([](json& j) { j["name"] = "Mine"; j["vendor"] = ""; });
        Spec held     = spec_with([](json& j) { j["name"] = "Held"; j["vendor"] = ""; });
        CHECK(find_matching({held}, novendor).empty()); // two blank vendors on one address are not "the same vendor"
        CHECK(find_matching({}, cpl3d()).empty());
    }
    SECTION("several matches come back in order")
    {
        Spec second = spec_with([](json& j) { j["name"] = "Second"; });
        second.id   = "second-3333";
        Spec third = spec_with([](json& j) { j["name"] = "cpl3d"; j["base_url"] = "https://elsewhere.example.com"; });
        third.id = "third-4444";
        CHECK(find_matching({a, other, second, third}, cpl3d()) == std::vector<size_t> { 0, 2, 3 });
    }
}

TEST_CASE("vendors: what an update keeps, forgets and clears", "[Vendors]")
{
    const Spec old = spec_with([](json& j) { j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); });

    SECTION("the same connector again: everything stays")
    {
        const UpdatePlan p = plan_update(old, old);
        CHECK_FALSE(p.origin_changed);
        CHECK(p.old_origin == "https://www.cpl3d.com");
        CHECK(p.new_origin == p.old_origin);
        CHECK(p.keep_slots == std::vector<std::string> { "auth", "header:X-App-Key" });
        CHECK(p.drop_slots.empty());
        CHECK_FALSE(p.reset_cache);
    }
    SECTION("another API address is flagged, and the list no longer fits")
    {
        const UpdatePlan p = plan_update(old, spec_with([](json& j) { j["base_url"] = "https://evil.example.org";
                                                                         j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); }));
        CHECK(p.origin_changed);
        CHECK(p.old_origin == "https://www.cpl3d.com");
        CHECK(p.new_origin == "https://evil.example.org");
        CHECK(p.reset_cache);
        CHECK(p.keep_slots.size() == 2); // the caller must not apply it without the user's explicit choice
    }
    SECTION("a port or scheme change is a different origin, a path under the same host is not")
    {
        CHECK(plan_update(old, spec_with([](json& j) { j["base_url"] = "https://www.cpl3d.com:8443"; })).origin_changed);
        CHECK(plan_update(old, spec_with([](json& j) { j["base_url"] = "https://cpl3d.com"; })).origin_changed);
        const UpdatePlan same_host = plan_update(old, spec_with([](json& j) { j["base_url"] = "https://www.cpl3d.com/api/v2"; }));
        CHECK_FALSE(same_host.origin_changed);
        CHECK(same_host.reset_cache); // but the list comes from somewhere else now
    }
    SECTION("secret slots that are gone, or that now ask for something else, are forgotten")
    {
        // the secret header removed
        UpdatePlan p = plan_update(old, cpl3d());
        CHECK(p.keep_slots == std::vector<std::string> { "auth" });
        CHECK(p.drop_slots == std::vector<std::string> { "header:X-App-Key" });
        // a bearer token that becomes the X-Api-Key header: the old value was a different credential
        p = plan_update(old, spec_with([](json& j) { j["auth"] = {{"type", "header"}, {"name", "X-Api-Key"}};
                                                       j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); }));
        CHECK(p.keep_slots == std::vector<std::string> { "header:X-App-Key" });
        CHECK(p.drop_slots == std::vector<std::string> { "auth" });
        // bearer to basic: the token is not the password
        p = plan_update(old, spec_with([](json& j) { j["auth"] = {{"type", "basic"}}; }));
        CHECK(p.keep_slots.empty());
        CHECK(p.drop_slots == std::vector<std::string> { "auth", "header:X-App-Key" });
        // no sign-in any more
        p = plan_update(old, spec_with([](json& j) { j["auth"] = {{"type", "none"}}; }));
        CHECK(p.drop_slots == std::vector<std::string> { "auth", "header:X-App-Key" });
        // the same header under another case/name is a different slot
        p = plan_update(old, spec_with([](json& j) { j["headers"] = json::array({{{"name", "X-Other-Key"}, {"secret", true}}}); }));
        CHECK(p.keep_slots == std::vector<std::string> { "auth" });
        CHECK(p.drop_slots == std::vector<std::string> { "header:X-App-Key" });
        // a new secret slot has nothing stored yet and is simply not listed
        p = plan_update(cpl3d(), old);
        CHECK(p.keep_slots == std::vector<std::string> { "auth" });
        CHECK(p.drop_slots.empty());
    }
    SECTION("the fetched list is dropped when it comes from another list, read again in full when it is read differently")
    {
        const auto with_key = [](const std::function<void(json&)>& change) {
            return spec_with([&](json& j) { change(j); j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); });
        };
        for (const std::function<void(json&)>& change : std::vector<std::function<void(json&)>> {
                 [](json& j) { j["list"]["path"] = "/api/v2/library"; },
                 [](json& j) { j["list"]["items"] = "results"; },
                 [](json& j) { j["list"]["query"] = {{"sort", "name"}}; },
             }) {
            const UpdatePlan p = plan_update(old, with_key(change));
            CHECK(p.reset_cache);
            CHECK(p.needs_full);
        }
        for (const std::function<void(json&)>& change : std::vector<std::function<void(json&)>> {
                 [](json& j) { j["list"]["paging"]["type"] = "offset"; },
                 [](json& j) { j["list"]["paging"]["size"] = 50; },
                 [](json& j) { j["list"]["since"] = {{"param", ""}, {"field", ""}}; },
                 [](json& j) { j["fields"]["name"] = "title"; },
                 [](json& j) { j["fields"]["page_url"] = "https://www.cpl3d.com/dashboard/models/{type}/{slug}"; },
                 [](json& j) { j["files"]["path"] = "versions"; },
                 [](json& j) { j["files"]["fields"]["size"] = "bytes"; },
                 [](json& j) { j["license"] = "Commercial"; },
                 [](json& j) { j["download"]["path"] = "/api/v2/download/{sub.id}"; },
                 [](json& j) { j["download"]["direct_field"] = "file_url"; },
             }) {
            const UpdatePlan p = plan_update(old, with_key(change));
            CHECK_FALSE(p.reset_cache);
            CHECK(p.needs_full);
        }
        for (const std::function<void(json&)>& change : std::vector<std::function<void(json&)>> {
                 [](json& j) { j["name"] = "CPL3D (renamed)"; },
                 [](json& j) { j["download"]["limited"] = false; },
                 [](json& j) { j["quota"]["limit"] = "X-Other-Limit"; },
             }) {
            const UpdatePlan p = plan_update(old, with_key(change));
            CHECK_FALSE(p.reset_cache);
            CHECK_FALSE(p.needs_full);
        }
    }
}

TEST_CASE("vendors: which settings changes need a full fetch", "[Vendors]")
{
    const Spec base = cpl3d();
    CHECK_FALSE(needs_full_fetch(base, base));
    // only credentials and what carries them: no
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["auth"] = {{"type", "header"}, {"name", "X-Api-Key"}}; })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["auth"] = {{"type", "none"}}; })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["headers"] = json::array({{{"name", "X-App-Key"}, {"secret", true}}}); })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["headers"] = json::array({{{"name", "X-Client"}, {"value", "EdgeSlicer"}}}); })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["name"] = "Mine"; j["vendor"] = "Somebody"; })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["quota"] = {{"used", ""}, {"limit", ""}, {"resets", ""}}; })));
    CHECK_FALSE(needs_full_fetch(base, spec_with([](json& j) { j["download"]["limited"] = false; })));
    // how items are read: yes
    CHECK(needs_full_fetch(base, spec_with([](json& j) { j["base_url"] = "https://api.cpl3d.example"; })));
    CHECK(needs_full_fetch(base, spec_with([](json& j) { j["fields"]["page_url"] = "https://www.cpl3d.com/m/{type}/{slug}"; })));
    CHECK(needs_full_fetch(base, spec_with([](json& j) { j["files"]["fields"]["variant"] = "kind"; })));
    CHECK(needs_full_fetch(base, spec_with([](json& j) { j["download"]["url_field"] = "link"; })));
    CHECK(needs_full_fetch(base, spec_with([](json& j) { j["list"]["paging"]["has_more"] = ""; j["list"]["paging"]["total"] = "total"; })));
}

TEST_CASE("vendors: a sync after a settings change reads every model again", "[Vendors]")
{
    const Spec        s = spec_from_json(cpl3d_spec_json());
    FakeVendor        vendor(5);
    std::atomic<bool> cancel { false };
    HttpFn            http = [&vendor](const Request& r) { return vendor(r); };

    SyncResult first = sync(s, cpl3d_secrets(), Cache(), http, cancel, 1000);
    REQUIRE(first.ok);
    CHECK_FALSE(first.cache.needs_full);

    // Nothing changed on the vendor's side; the settings did. Marked, the next sync is not incremental
    // (no updated_since) and replaces every item; it clears the mark.
    Cache marked      = first.cache;
    marked.needs_full = true;
    vendor.log.clear();
    SyncResult again = sync(s, cpl3d_secrets(), marked, http, cancel, 2000);
    REQUIRE(again.ok);
    CHECK(again.requests == 3);
    CHECK(vendor.log[0].url.find("updated_since") == std::string::npos);
    CHECK(again.cache.items.size() == 5);
    CHECK_FALSE(again.cache.needs_full);

    // Without the mark the same state is incremental, and a failed or partial sync keeps the mark.
    vendor.log.clear();
    SyncResult incremental = sync(s, cpl3d_secrets(), first.cache, http, cancel, 3000);
    CHECK(vendor.log[0].url.find("updated_since") != std::string::npos);
    CHECK_FALSE(incremental.cache.needs_full);
    FakeVendor down(5);
    down.fail_status = 500;
    HttpFn broken   = [&down](const Request& r) { return down(r); };
    SyncResult failed = sync(s, cpl3d_secrets(), marked, broken, cancel, 4000);
    CHECK_FALSE(failed.ok);
    CHECK(failed.cache.needs_full);

    // The mark survives the cache file.
    CHECK(cache_from_json(json::parse(cache_to_json(marked).dump())).needs_full);
    CHECK_FALSE(cache_from_json(json::parse(cache_to_json(first.cache).dump())).needs_full);
    CHECK_FALSE(cache_from_json(json::parse(R"({"items":[],"needs_full":"yes"})")).needs_full);
}

TEST_CASE("vendors: thumbnails moved on the vendor's side come back with a full read", "[Vendors]")
{
    const Spec        s = spec_from_json(cpl3d_spec_json());
    FakeVendor        vendor(5);
    std::atomic<bool> cancel { false };
    HttpFn            http = [&vendor](const Request& r) { return vendor(r); };

    SyncResult first = sync(s, cpl3d_secrets(), Cache(), http, cancel, 1000);
    REQUIRE(first.ok);
    CHECK(first.cache.full_at == 1000); // a complete read with no `since`
    REQUIRE(first.cache.items.size() == 5);
    for (const Item& i : first.cache.items)
        CHECK(i.thumbnail.find("/thumbs/") != std::string::npos);

    // The vendor moves its images; the models' files did not change, so files_updated_at stays.
    for (json& m : vendor.models)
        m["thumbnail"] = "/images/wm/" + std::to_string(m["id"].get<int>()) + ".webp";

    // Fetch Changes asks only for what changed since: the old (now dead) addresses stay.
    SyncResult incremental = sync(s, cpl3d_secrets(), first.cache, http, cancel, 2000);
    REQUIRE(incremental.ok);
    CHECK(incremental.cache.full_at == 1000); // not a full read
    for (const Item& i : incremental.cache.items)
        CHECK(i.thumbnail.find("/thumbs/") != std::string::npos);

    // A full read picks the new addresses up and records when it happened.
    SyncOptions full;
    full.full = true;
    SyncResult again = sync(s, cpl3d_secrets(), incremental.cache, http, cancel, 3000);
    CHECK(again.cache.full_at == 1000); // without full: still incremental
    SyncResult fresh = sync(s, cpl3d_secrets(), incremental.cache, http, cancel, 4000, full);
    REQUIRE(fresh.ok);
    CHECK(fresh.cache.full_at == 4000);
    for (const Item& i : fresh.cache.items)
        CHECK(i.thumbnail.find("/images/wm/") != std::string::npos);

    // A failed full read records nothing.
    FakeVendor down(5);
    down.fail_status = 503;
    HttpFn     broken = [&down](const Request& r) { return down(r); };
    SyncResult failed = sync(s, cpl3d_secrets(), incremental.cache, broken, cancel, 5000, full);
    CHECK_FALSE(failed.ok);
    CHECK(failed.cache.full_at == 1000);

    // full_at survives the cache file; files written before it existed read as 0 (not recorded).
    CHECK(cache_from_json(json::parse(cache_to_json(fresh.cache).dump())).full_at == 4000);
    CHECK(cache_from_json(json::parse(R"({"items":[]})")).full_at == 0);
    CHECK(cache_from_json(json::parse(R"({"items":[],"full_at":"soon"})")).full_at == 0);
}

TEST_CASE("vendors: which thumbnail answers mean a dead address, and when that starts a full read", "[Vendors]")
{
    // Gone for good: CPL3D's old storage answers 400 "Bucket not found"; 403, 404 and 410 are the usual ones.
    for (int status : {400, 401, 403, 404, 410, 451})
        CHECK(thumbnail_gone(status));
    // Not gone: success, redirects, no answer, slow down, server trouble.
    for (int status : {0, 200, 204, 301, 302, 408, 425, 429, 500, 502, 503, 504})
        CHECK_FALSE(thumbnail_gone(status));

    // Worth one more try at once: no answer, a timeout, a server error. Never a 429 or a 4xx.
    for (int status : {0, 408, 500, 502, 503, 504})
        CHECK(thumbnail_retry(status));
    for (int status : {200, 400, 404, 410, 429})
        CHECK_FALSE(thumbnail_retry(status));

    Cache c;
    const int64_t now = 10'000'000;
    CHECK_FALSE(refresh_for_gone_thumbnails(c, now)); // nothing listed: nothing to refresh
    c.items.push_back(Item {});
    c.items.back().id = "1";
    CHECK(refresh_for_gone_thumbnails(c, now)); // no full read recorded (a cache from before full_at)
    c.full_at = now - 60;
    CHECK_FALSE(refresh_for_gone_thumbnails(c, now)); // just read in full: the vendor still lists the dead URL
    c.full_at = now - GONE_THUMBS_REFRESH_GAP + 1;
    CHECK_FALSE(refresh_for_gone_thumbnails(c, now));
    c.full_at = now - GONE_THUMBS_REFRESH_GAP;
    CHECK(refresh_for_gone_thumbnails(c, now)); // a week on: once more
    c.full_at = now + 3600;
    CHECK(refresh_for_gone_thumbnails(c, now)); // the clock went back: not trusted
}

TEST_CASE("vendors: the default name of a downloaded file never has a doubled extension", "[Vendors]")
{
    // label, extension from the address ("" = indirect download), expected
    const std::vector<std::tuple<std::string, std::string, std::string>> cases {
        {"x.3mf", "", "x.3mf"},
        {"x", "", "x.3mf"},
        {"x", ".3mf", "x.3mf"},
        {"x.STL", ".stl", "x.stl"},
        {"x.STL", "", "x.stl"},
        {"x.gcode.3mf", "", "x.gcode.3mf"},
        {"x.gcode.3mf", ".3mf", "x.gcode.3mf"},
        {"x.3mf", ".stl", "x.stl"},
        {"x.3mf.3mf", "", "x.3mf"},
        {"x.3mf.3mf", ".3mf", "x.3mf"},
        {"Alolan Vulpix - 0037 Alolan Vulpix MC.3mf", "", "Alolan Vulpix - 0037 Alolan Vulpix MC.3mf"},
        {"Alolan Vulpix - 0037 Alolan Vulpix MC.3MF ", ".3mf", "Alolan Vulpix - 0037 Alolan Vulpix MC.3mf"},
        {"a.step", "", "a.step"},
        {"a.zip", ".3mf", "a.3mf"},
        {"v1.2 final", "", "v1.2 final.3mf"}, // ".2 final" is no model extension
        {"x.obj", ".STP", "x.stp"},
        {"x", "stl", "x.3mf"},               // an address extension must start with a dot
        {".3mf", "", ".3mf"},
    };
    for (const auto& [label, url_ext, expected] : cases) {
        INFO(label << " + [" << url_ext << "]");
        // ".3mf" alone has no base name: the sanitizer used by the app gives it one
        const auto name = download_file_name(label, url_ext, [](std::string n) { return n.empty() ? std::string("model") : n; });
        if (label == ".3mf")
            CHECK(name == "model.3mf");
        else
            CHECK(name == expected);
        // and the result never ends in two model extensions
        const std::string ext = model_extension(name);
        CHECK(model_extension(name.substr(0, name.size() - ext.size())).empty());
    }
    CHECK(model_extension("a.GCODE.3MF") == ".gcode.3mf");
    CHECK(model_extension("a.3mf") == ".3mf");
    CHECK(model_extension("https://x.example.com/f/a.stl") == ".stl");
    CHECK(model_extension("noext").empty());
    CHECK(model_extension("a.gcode").empty());
}

namespace {
// Typographic quotes in UTF-8, built from escapes so the file's encoding cannot change them.
const std::string LDQ = "\xE2\x80\x9C", RDQ = "\xE2\x80\x9D"; // U+201C, U+201D
const std::string RSQ = "\xE2\x80\x99";                          // U+2019

// `s` with every plain double quote swapped for a curly one, opening then closing in turn.
std::string smart_quoted(const std::string& s)
{
    std::string out;
    bool        open = true;
    for (char c : s) {
        if (c == '"') {
            out += open ? LDQ : RDQ;
            open = !open;
        } else
            out += c;
    }
    return out;
}
} // namespace

TEST_CASE("vendors: smart quotes are corrected only when the JSON does not parse as it is", "[Vendors]")
{
    SECTION("valid JSON is left unchanged")
    {
        json j;
        bool fixed = true;
        REQUIRE(parse_json_lenient(CPL3D_TEMPLATE, j, &fixed));
        CHECK_FALSE(fixed);
        CHECK(j == json::parse(CPL3D_TEMPLATE));
    }
    SECTION("a smart-quoted connector parses after the fallback")
    {
        const std::string bad = smart_quoted(CPL3D_TEMPLATE);
        REQUIRE(bad != std::string(CPL3D_TEMPLATE));
        CHECK_THROWS(json::parse(bad));
        json j;
        bool fixed = false;
        REQUIRE(parse_json_lenient(bad, j, &fixed));
        CHECK(fixed);
        CHECK(j == json::parse(CPL3D_TEMPLATE));

        const ImportResult r = import_check(bad);
        CHECK(r.ok);
        CHECK(r.spec.name == "CPL3D");
    }
    SECTION("curly quotes inside the string values of valid JSON are kept exactly")
    {
        const std::string text = "{\"name\": \"Ace" + RSQ + "s " + LDQ + "shop" + RDQ + "\", \"n\": 1}";
        json j;
        bool fixed = true;
        REQUIRE(parse_json_lenient(text, j, &fixed));
        CHECK_FALSE(fixed);
        CHECK(j["name"].get<std::string>() == "Ace" + RSQ + "s " + LDQ + "shop" + RDQ);
    }
    SECTION("garbage still fails with the same message")
    {
        json j;
        bool fixed = true;
        CHECK_FALSE(parse_json_lenient("not json at all", j, &fixed));
        CHECK_FALSE(fixed);
        CHECK_FALSE(parse_json_lenient(LDQ + "a" + RDQ + ": ", j));
        const ImportResult r = import_check(LDQ + "name" + RDQ + ": " + LDQ + "x");
        CHECK_FALSE(r.ok);
        CHECK(r.error == "That is not valid JSON.");
        CHECK(import_check("not json at all").error == "That is not valid JSON.");
    }
    SECTION("the normaliser maps every listed quote and nothing else")
    {
        CHECK(normalize_smart_quotes(LDQ + "\xE2\x80\x9E\xE2\x80\xB3" + RDQ) == "\"\"\"\"");
        CHECK(normalize_smart_quotes("\xE2\x80\x98" + RSQ + "\xE2\x80\xB2") == std::string(3, char(39)));
        CHECK(normalize_smart_quotes("a\xE2\x80\x93" "b\xC3\xA9") == "a\xE2\x80\x93" "b\xC3\xA9"); // en dash, e-acute
        CHECK(normalize_smart_quotes("\xE2\x80") == "\xE2\x80");                                 // truncated sequence
    }
}

TEST_CASE("vendors: a mapping starting with = is a fixed value", "[Vendors]")
{
    json j = cpl3d_spec_json();
    j["license"] = "Commercial";
    j["fields"]["designer"]    = "=N3D";
    j["fields"]["license"]     = "=";
    j["fields"]["tags"]        = "= a, b ,a";
    j["fields"]["description"] = "==x";
    j["fields"]["id"]          = "=same"; // never a literal: every item would collapse into one
    const Spec s = spec_from_json(j);
    json m1 = FakeVendor::model(1, "2026-09-01T00:00:00Z"), m2 = FakeVendor::model(2, "2026-09-02T00:00:00Z");
    m1["designer"] = "ignored";
    const std::vector<Item> items = map_items(s, {{"models", {m1, m2}}});
    REQUIRE(items.size() == 2);
    for (const Item& i : items) {
        CHECK(i.designer == "N3D");
        CHECK(i.license == "Commercial"); // "=" alone is empty, so the connector's default applies
        CHECK(i.tags == std::vector<std::string>{"a", "b"});
        CHECK(i.description == "=x");
    }
    CHECK(items[0].id != items[1].id);
    CHECK(to_csv("CPL3D", "CPL3D", items).find(",N3D,Commercial,a; b,") != std::string::npos);

    j["fields"]["designer"] = "author"; // no "=": still a path
    m1["author"] = "Ann";
    CHECK(map_items(spec_from_json(j), {{"models", {m1}}})[0].designer == "Ann");
}

// ---- the download endpoint's method (GET, or POST with an empty body) ----

namespace {
// A connector whose download endpoint is a POST, shaped like a vendor's
// POST /designs/{slug}/files/{fileId}/download (no real vendor, no real key).
json post_download_spec_json()
{
    json j = cpl3d_spec_json();
    j["download"] = {{"path", "/designs/{id}/files/{sub.id}/download"}, {"method", "POST"}, {"url_field", "url"}};
    return j;
}
} // namespace

TEST_CASE("vendors: the download method is GET unless the connector says POST", "[Vendors]")
{
    // Existing connectors have no "method": they load and behave as before.
    const Spec plain = spec_from_json(cpl3d_spec_json());
    CHECK(plain.download_method == "GET");
    CHECK_FALSE(spec_to_json(plain)["download"].contains("method")); // the file stays as it was
    CHECK(spec_to_json(plain) == spec_to_json(spec_from_json(spec_to_json(plain))));

    json empty = cpl3d_spec_json();
    empty["download"]["method"] = "";
    CHECK(spec_from_json(empty).download_method == "GET");
    json null_method = cpl3d_spec_json();
    null_method["download"]["method"] = nullptr;
    CHECK(spec_from_json(null_method).download_method == "GET");

    SECTION("POST is parsed (any case), written and read back")
    {
        json lc = post_download_spec_json();
        lc["download"]["method"] = " post ";
        CHECK(spec_from_json(lc).download_method == "POST");
        const Spec post = spec_from_json(post_download_spec_json());
        CHECK(post.download_method == "POST");
        const json out = spec_to_json(post);
        CHECK(out["download"]["method"] == "POST");
        CHECK(spec_from_json(out).download_method == "POST");
        json explicit_get = cpl3d_spec_json();
        explicit_get["download"]["method"] = "get";
        CHECK(spec_from_json(explicit_get).download_method == "GET");
    }
    SECTION("anything else is refused")
    {
        for (const json& bad : {json("PUT"), json("DELETE"), json("PATCH"), json("GET POST"), json(1), json(true), json::array()}) {
            json j = cpl3d_spec_json();
            j["download"]["method"] = bad;
            INFO(j["download"].dump());
            CHECK_THROWS_AS(spec_from_json(j), std::runtime_error);
        }
    }
    SECTION("a change of method is a change of settings")
    {
        CHECK(needs_full_fetch(plain, spec_from_json(post_download_spec_json())) == true);
        json only = cpl3d_spec_json();
        only["download"]["method"] = "POST";
        CHECK(needs_full_fetch(plain, spec_from_json(only)));
        CHECK_FALSE(needs_full_fetch(spec_from_json(only), spec_from_json(only)));
    }
    SECTION("an imported connector keeps it")
    {
        const ImportResult r = import_check(post_download_spec_json().dump());
        REQUIRE(r.ok);
        CHECK(r.spec.download_method == "POST");
        CHECK(r.json["download"]["method"] == "POST");
    }
}

TEST_CASE("vendors: a POST download request has an empty body and the same credentials", "[Vendors]")
{
    const Spec s = spec_from_json(post_download_spec_json());
    const std::vector<Item> items = map_items(s, {{"models", {FakeVendor::model(3, "x")}}});
    REQUIRE(items.size() == 1);
    Request r;
    bool    direct = true;
    REQUIRE(build_download_request(s, cpl3d_secrets(), items[0], &items[0].subs[0], r, direct));
    CHECK_FALSE(direct);
    CHECK(r.method == "POST");
    CHECK(r.url == "https://www.cpl3d.com/api/v1/designs/3/files/103/download");
    CHECK(header_of(r, "Authorization") == std::string("Bearer ") + KEY);
    CHECK(header_of(r, "X-App-Key") == APP_KEY);

    // A GET connector still builds a GET.
    const Spec g = spec_from_json(cpl3d_spec_json());
    Request    gr;
    REQUIRE(build_download_request(g, cpl3d_secrets(), items[0], &items[0].subs[0], gr, direct));
    CHECK(gr.method == "GET");

    SECTION("fetch() sends the POST, with credentials to the API's own site only")
    {
        std::vector<Request> log;
        HttpFn http = [&](const Request& q) {
            log.push_back(q);
            Response resp;
            resp.status = 200;
            resp.body   = R"({"url":"https://cdn.example/file.3mf"})";
            return resp;
        };
        std::string error;
        const Response answer = fetch(s, cpl3d_secrets(), http, r.url, true, nullptr, 5, s.download_method);
        REQUIRE(log.size() == 1);
        CHECK(log[0].method == "POST");
        CHECK(log[0].url == r.url);
        CHECK(header_of(log[0], "Authorization") == std::string("Bearer ") + KEY);
        CHECK(resolve_download(s, cpl3d_secrets(), answer, error) == "https://cdn.example/file.3mf");

        // The file link the endpoint returned is fetched with GET and no credentials.
        log.clear();
        fetch(s, cpl3d_secrets(), http, "https://cdn.example/file.3mf", true);
        REQUIRE(log.size() == 1);
        CHECK(log[0].method == "GET");
        CHECK(log[0].headers.empty());
    }
    SECTION("a POST to another site gets no credentials")
    {
        std::vector<Request> log;
        HttpFn http = [&](const Request& q) {
            log.push_back(q);
            return Response();
        };
        fetch(s, cpl3d_secrets(), http, "https://elsewhere.example/designs/3/download", true, nullptr, 5, "POST");
        REQUIRE(log.size() == 1);
        CHECK(log[0].method == "POST");
        CHECK(log[0].headers.empty());
    }
    SECTION("redirects: 307 keeps the POST (credentials only at home), 302 goes on as a GET")
    {
        std::vector<Request> log;
        HttpFn http = [&](const Request& q) {
            log.push_back(q);
            Response resp;
            if (q.url == "https://www.cpl3d.com/api/v1/a") {
                resp.status              = 307;
                resp.headers["location"] = "https://other.example/b";
            } else if (q.url == "https://www.cpl3d.com/api/v1/c") {
                resp.status              = 302;
                resp.headers["location"] = "/api/v1/d";
            } else
                resp.status = 200;
            return resp;
        };
        fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/a", true, nullptr, 5, "POST");
        REQUIRE(log.size() == 2);
        CHECK(log[0].method == "POST");
        CHECK(log[1].method == "POST");
        CHECK(log[1].headers.empty());
        log.clear();
        fetch(s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/c", true, nullptr, 5, "POST");
        REQUIRE(log.size() == 2);
        CHECK(log[0].method == "POST");
        CHECK(log[1].method == "GET");
        CHECK(header_of(log[1], "Authorization") == std::string("Bearer ") + KEY);
    }
    SECTION("list and search requests stay GET")
    {
        std::vector<Request> log;
        FakeVendor           vendor(1);
        HttpFn               http = [&](const Request& q) {
            log.push_back(q);
            return vendor(q);
        };
        std::atomic<bool> cancel { false };
        const SyncResult  sync_result = sync(s, cpl3d_secrets(), Cache(), http, cancel, 1000);
        CHECK(sync_result.ok);
        REQUIRE_FALSE(log.empty());
        for (const Request& q : log)
            CHECK(q.method == "GET");
    }
}

TEST_CASE("vendors: a placeholder the connector does not know is reported", "[Vendors]")
{
    // The valid ones, and the page URL template, which is filled from the raw item.
    CHECK(template_problems(spec_from_json(cpl3d_spec_json())).empty());
    CHECK(template_problems(spec_from_json(post_download_spec_json())).empty());
    json page = cpl3d_spec_json();
    page["fields"]["page_url"] = "https://www.cpl3d.com/m/{type}/{slug}";
    CHECK(template_problems(spec_from_json(page)).empty()); // any item field is fine there

    auto problem = [](const std::function<void(json&)>& edit) {
        json j = cpl3d_spec_json();
        edit(j);
        const Spec s = spec_from_json(j); // still loads: an old saved connector must not vanish
        return template_problems(s);
    };
    const std::string slug = problem([](json& j) { j["download"]["path"] = "/designs/{slug}/files/{fileId}/download"; });
    CHECK(slug.find("{slug}") != std::string::npos);
    CHECK(slug.find("{id} {name} {sub.id} {sub.name} {sub.variant}") != std::string::npos);
    const std::string file_id = problem([](json& j) { j["download"]["path"] = "/designs/{id}/files/{fileId}/download"; });
    CHECK(file_id.find("{fileId}") != std::string::npos);
    CHECK(file_id.find("{id}/") == std::string::npos); // names the one that is wrong
    CHECK(problem([](json& j) { j["download"]["path"] = "/d/{sub.nope}"; }).find("{sub.nope}") != std::string::npos);
    CHECK_FALSE(problem([](json& j) { j["download"]["path"] = "/d/{}"; }).empty());
    CHECK_FALSE(problem([](json& j) { j["download"]["path"] = "/d/{id"; }).empty());
    CHECK_FALSE(problem([](json& j) { j["fields"]["page_url"] = "https://x.example/{}"; }).empty());
    CHECK_FALSE(problem([](json& j) { j["fields"]["page_url"] = "https://x.example/{sub.id}"; }).empty());
    CHECK(problem([](json& j) { j["download"]["path"] = "/d/{id}?p={sub.variant}&n={name}&s={sub.name}"; }).empty());

    SECTION("an imported connector with one is refused with the message")
    {
        json j = cpl3d_spec_json();
        j["download"]["path"] = "/designs/{slug}/files/{fileId}/download";
        const ImportResult r = import_check(j.dump());
        CHECK_FALSE(r.ok);
        CHECK(r.error.find("{slug}") != std::string::npos);
    }
}

TEST_CASE("vendors: connector files written before the download method existed load unchanged", "[Vendors]")
{
    // Every download shape the other tests use, as it was written then.
    for (const char* text : {
             R"({"name":"A","base_url":"https://a.example/api","download":{"path":"/m/{id}/download?profile={sub.id}","url_field":"download_url","limited":true}})",
             R"({"name":"B","base_url":"https://b.example/api","download":{"direct_field":"file_url"}})",
             R"({"name":"C","base_url":"https://c.example/api"})",
             R"({"name":"D","base_url":"https://d.example/api","download":{"path":"/f/{sub.id}"}})"}) {
        const Spec s = spec_from_json(json::parse(text));
        INFO(text);
        CHECK(s.download_method == "GET");
        CHECK(template_problems(s).empty());
        const json out = spec_to_json(s);
        CHECK_FALSE(out["download"].contains("method"));
        CHECK(spec_to_json(spec_from_json(out)) == out);
    }
}

// ---- a download endpoint that answers with the file itself ----

namespace {
// What a vendor's server does with a request: a 2xx body goes to the sink in small pieces (after
// on_head), like the app's HTTP call; anything else is returned whole.
Response serve(const Request& q, int status, std::map<std::string, std::string> headers, const std::string& body)
{
    Response r;
    r.status  = status;
    r.headers = headers;
    if (status >= 200 && status < 300 && q.sink) {
        if (q.on_head)
            q.on_head(status, headers);
        for (size_t i = 0; i < body.size(); i += 7)
            if (!q.sink(body.data() + i, std::min<size_t>(7, body.size() - i)))
                break;
    } else
        r.body = body;
    return r;
}

json file_answer_spec_json(bool with_url_field)
{
    json j = cpl3d_spec_json();
    j["download"] = {{"path", "/designs/{id}/files/{sub.id}/download"}, {"method", "POST"}};
    if (with_url_field)
        j["download"]["url_field"] = "url";
    else
        j["download"]["url_field"] = "";
    return j;
}

struct Saved
{
    bool        begun { false };
    std::string name, data;
};
EndpointResult call_endpoint(const Spec& s, const HttpFn& http, Saved& saved)
{
    return call_download_endpoint(
        s, cpl3d_secrets(), http, "https://www.cpl3d.com/api/v1/designs/3/files/103/download",
        [&saved](const std::string& name) {
            saved.begun = true;
            saved.name  = name;
            return true;
        },
        [&saved](const char* d, size_t n) {
            saved.data.append(d, n);
            return true;
        });
}
} // namespace

TEST_CASE("vendors: a download endpoint may answer with the file itself", "[Vendors]")
{
    const Spec s = spec_from_json(file_answer_spec_json(false));
    CHECK(s.download_url_path.empty()); // blank link field: the answer is the file
    std::string model("PK\x03\x04 binary ", 12);
    model.push_back('\0');
    model += "\xff\xfe model data that is longer than one piece";

    SECTION("a binary answer is saved as the file, byte for byte")
    {
        std::vector<Request> log;
        HttpFn http = [&](const Request& q) {
            log.push_back(q);
            return serve(q, 200, {{"content-type", "application/octet-stream"}}, model);
        };
        Saved saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.kind == EndpointResult::Kind::File);
        CHECK(e.status == 200);
        CHECK(e.content_type == "application/octet-stream");
        CHECK(e.size == int64_t(model.size()));
        CHECK(saved.begun);
        CHECK(saved.data == model);
        CHECK(saved.name.empty());
        REQUIRE(log.size() == 1);
        CHECK(log[0].method == "POST");
        CHECK(header_of(log[0], "Authorization") == std::string("Bearer ") + KEY);
    }
    SECTION("a model media type or a zip is a file too, even when the connector names a link field")
    {
        const Spec with_link = spec_from_json(file_answer_spec_json(true));
        HttpFn     http      = [&](const Request& q) { return serve(q, 200, {{"content-type", "model/3mf"}}, model); };
        Saved      saved;
        CHECK(call_endpoint(with_link, http, saved).kind == EndpointResult::Kind::File);
        CHECK(saved.data == model);
    }
    SECTION("the name in Content-Disposition is reported")
    {
        HttpFn http = [&](const Request& q) {
            return serve(q, 200, {{"content-type", "application/octet-stream"}, {"content-disposition", "attachment; filename=\"AMS V2.3mf\""}}, model);
        };
        Saved saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.file_name == "AMS V2.3mf");
        CHECK(saved.name == "AMS V2.3mf");
        CHECK(content_disposition_name("attachment; filename*=UTF-8''Benchy%20v2.3mf") == "Benchy v2.3mf");
        CHECK(content_disposition_name("attachment; filename=\"a.3mf\"; filename*=UTF-8''b%20c.3mf") == "b c.3mf");
        CHECK(content_disposition_name("attachment; filename=plain.stl") == "plain.stl");
        CHECK(content_disposition_name("attachment; filename=\"../../evil.3mf\"") == "evil.3mf");
        CHECK(content_disposition_name("attachment").empty());
        CHECK(content_disposition_name("").empty());
    }
    SECTION("a redirect to the file: followed as a GET, no credentials off-site")
    {
        std::vector<Request> log;
        HttpFn http = [&](const Request& q) {
            log.push_back(q);
            if (q.url.find("/download") != std::string::npos)
                return serve(q, 302, {{"location", "https://cdn.example/files/f.3mf"}}, "");
            return serve(q, 200, {{"content-type", "application/octet-stream"}, {"content-disposition", "attachment; filename=f.3mf"}}, model);
        };
        Saved saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.kind == EndpointResult::Kind::File);
        CHECK(saved.data == model);
        CHECK(saved.name == "f.3mf");
        REQUIRE(log.size() == 2);
        CHECK(log[0].method == "POST");
        CHECK(log[1].method == "GET");
        CHECK(log[1].headers.empty());
        CHECK(log[1].url == "https://cdn.example/files/f.3mf");
    }
    SECTION("an HttpFn that returns the body whole is handled too")
    {
        HttpFn http = [&](const Request&) {
            Response r;
            r.status  = 200;
            r.headers = {{"content-type", "application/zip"}};
            r.body    = model;
            return r;
        };
        Saved saved;
        CHECK(call_endpoint(s, http, saved).kind == EndpointResult::Kind::File);
        CHECK(saved.data == model);
    }
}

TEST_CASE("vendors: a download endpoint answering with JSON still gives a link", "[Vendors]")
{
    const Spec s = spec_from_json(file_answer_spec_json(true));
    const std::string json_body = R"({"url":"https://cdn.example/file.3mf","expires_in":300})";
    for (const char* type : {"application/json", "application/json; charset=utf-8", "application/vnd.api+json"}) {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {{"content-type", type}}, json_body); };
        Saved  saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        INFO(type);
        CHECK(e.kind == EndpointResult::Kind::Link);
        CHECK(e.link == "https://cdn.example/file.3mf");
        CHECK_FALSE(saved.begun);
    }
    SECTION("no Content-Type: a body that starts like JSON is JSON")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {}, "  " + json_body); };
        Saved  saved;
        CHECK(call_endpoint(s, http, saved).kind == EndpointResult::Kind::Link);
    }
    SECTION("JSON with no link field set is an error that says so")
    {
        const Spec blank = spec_from_json(file_answer_spec_json(false));
        HttpFn     http  = [&](const Request& q) { return serve(q, 200, {{"content-type", "application/json"}}, json_body); };
        Saved      saved;
        const EndpointResult e = call_endpoint(blank, http, saved);
        CHECK(e.kind == EndpointResult::Kind::Failed);
        CHECK(e.error.find("File link in its answer at") != std::string::npos);
        CHECK(e.error.find("application/json") != std::string::npos);
        CHECK_FALSE(saved.begun);
    }
    SECTION("JSON without the link at url_field is an error with the status")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {{"content-type", "application/json"}}, R"({"other":1})"); };
        Saved  saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.kind == EndpointResult::Kind::Failed);
        CHECK(e.error.find("no file address") != std::string::npos);
        CHECK(e.error.find("HTTP 200") != std::string::npos);
    }
}

TEST_CASE("vendors: a web page is never saved as a model, and failures say what came back", "[Vendors]")
{
    const Spec s = spec_from_json(file_answer_spec_json(false));
    SECTION("text/html with status 200")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {{"content-type", "text/html; charset=utf-8"}}, "<html><body>Sign in</body></html>"); };
        Saved  saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.kind == EndpointResult::Kind::Failed);
        CHECK(e.error.find("www.cpl3d.com answered with a web page instead of a file or JSON.") == 0);
        CHECK(e.error.find("text/html") != std::string::npos);
        CHECK_FALSE(saved.begun);
        CHECK(saved.data.empty());
    }
    SECTION("no Content-Type and a body that starts with <")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {}, "<!doctype html><title>x</title>"); };
        Saved  saved;
        CHECK(call_endpoint(s, http, saved).kind == EndpointResult::Kind::Failed);
        CHECK_FALSE(saved.begun);
    }
    SECTION("an error status keeps the API's message and adds status and content type")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 403, {{"content-type", "application/json"}}, R"({"error":"Downloads need a plan"})"); };
        Saved  saved;
        const EndpointResult e = call_endpoint(s, http, saved);
        CHECK(e.kind == EndpointResult::Kind::Failed);
        CHECK(e.status == 403);
        CHECK(e.error.find("Downloads need a plan") != std::string::npos);
        CHECK(e.error.find("HTTP 403") != std::string::npos);
        CHECK(e.error.find("application/json") != std::string::npos);
        CHECK(e.error.find(KEY) == std::string::npos);
    }
    SECTION("an empty 200 answer")
    {
        HttpFn http = [&](const Request& q) { return serve(q, 200, {{"content-type", "application/octet-stream"}}, ""); };
        Saved  saved;
        CHECK(call_endpoint(s, http, saved).kind != EndpointResult::Kind::Link);
    }
}

TEST_CASE("vendors: a blank link field means the answer is the file, an absent one keeps its old default", "[Vendors]")
{
    // Written before: a path and no url_field key reads the link at "url".
    json old = cpl3d_spec_json();
    old["download"] = {{"path", "/f/{sub.id}"}};
    CHECK(spec_from_json(old).download_url_path == "url");
    // A key that is there and blank: the answer is the file; it is written and read back as blank.
    json blank = cpl3d_spec_json();
    blank["download"] = {{"path", "/f/{sub.id}"}, {"url_field", ""}};
    const Spec b = spec_from_json(blank);
    CHECK(b.download_url_path.empty());
    CHECK(spec_from_json(spec_to_json(b)).download_url_path.empty());
    // Set: as before.
    CHECK(spec_from_json(cpl3d_spec_json()).download_url_path == "download_url");
}

TEST_CASE("vendors: a large model answer streams through unchanged", "[Vendors]")
{
    // The shape of a real answer: 200, model/3mf, a zip body of many MB, a quoted file name, a rate header.
    const Spec s = spec_from_json(file_answer_spec_json(true));
    std::string big("PK\x03\x04", 4);
    big.append(3u * 1024 * 1024, '\0');
    for (size_t i = 0; i < big.size(); i += 4099)
        big[i] = char(i / 4099);
    HttpFn http = [&](const Request& q) {
        Response r;
        r.status  = 200;
        r.headers = {{"content-type", "model/3mf"}, {"content-disposition", "attachment; filename=\"Big Model.3mf\""}, {"x-ratelimit-day-remaining", "41"}};
        if (q.on_head)
            q.on_head(200, r.headers);
        for (size_t i = 0; i < big.size(); i += 65536)
            q.sink(big.data() + i, std::min<size_t>(65536, big.size() - i));
        return r;
    };
    Saved saved;
    const EndpointResult e = call_endpoint(s, http, saved);
    CHECK(e.kind == EndpointResult::Kind::File);
    CHECK(e.size == int64_t(big.size()));
    CHECK(e.file_name == "Big Model.3mf");
    CHECK(saved.data == big);
}
