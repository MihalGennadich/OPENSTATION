#include "net/grounded_search.hpp"
#include <cassert>
#include <iostream>

using namespace openstation;
using json::Value;
namespace openstation {
HttpClientResponse http_perform(const HttpClientRequest&) { assert(false); return {}; }
}
static HttpClientResponse response(const std::string& body, int status = 200) {
    HttpClientResponse r; r.ok = true; r.status_code = status; r.body = body; return r;
}
static const char* oa = R"({"status":"completed","output":[
  {"type":"web_search_call","status":"completed"},
  {"type":"message","content":[{"type":"output_text","text":"Пылевые топи — Dustwallow Marsh.",
  "annotations":[{"type":"url_citation","url":"https://example.org/dustwallow","title":"Dustwallow Marsh"}]}]}]})";
static const char* google = R"({"candidates":[{"finishReason":"STOP","content":{"parts":[{"text":"Пылевые топи — Dustwallow Marsh."}]},
 "groundingMetadata":{"webSearchQueries":["Пылевые топи"],"groundingChunks":[{"web":{"uri":"https://example.org/dustwallow","title":"Dustwallow"}}],
 "groundingSupports":[{"segment":{"text":"Dustwallow Marsh"},"groundingChunkIndices":[0]}],"searchEntryPoint":{"renderedContent":"<div>Google</div>"}}}]})";
int main() {
    SearchOptions o; o.openai_key="secret-openai"; o.gemini_key="secret-google";
    int calls=0;
    auto transport=[&](const HttpClientRequest& req) {
        ++calls;
        assert(req.method=="POST" && req.verify_tls && req.max_redirects==0);
        assert(req.url=="https://api.openai.com/v1/responses");
        assert(req.headers.at("Authorization")=="Bearer secret-openai");
        assert(!req.headers.count("x-goog-api-key"));
        Value body,input; assert(json::Parser::parse(req.body,body));
        assert(body.get("tool_choice")->as_str()=="required");
        assert(!body.get("store")->as_bool());
        assert(json::Parser::parse(body.get("input")->as_str(),input));
        assert(input.get("original_question")->as_str()=="Пылевые топи");
        assert(input.get("query")->as_str()=="Hillsbrad");
        return response(oa);
    };
    auto r=grounded_web_search(o,"Hillsbrad","Пылевые топи",5,nullptr,transport);
    assert(r.get("ok")->as_bool() && r.get("count")->as_int()==1 && calls==1);
    assert(r.dump().find("secret-")==std::string::npos);
    // Both voice agents use auto; removing only OpenAI's key must still work.
    o.openai_key.clear();
    o.google_connect_host = "192.0.2.1";
    r=grounded_web_search(o,"Пылевые топи","",5,nullptr,[&](const auto& req) {
        ++calls;
        assert(req.url.find("generativelanguage.googleapis.com")!=std::string::npos);
        assert(req.headers.at("x-goog-api-key")=="secret-google");
        assert(req.connect_host_override=="192.0.2.1" && req.verify_tls);
        assert(req.max_redirects==0);
        assert(!req.headers.count("Authorization") && req.url.find("secret")==std::string::npos);
        return response(google);
    });
    assert(r.get("ok")->as_bool() && r.get("engine")->as_str()=="google_search");
    assert(r.get("searchSuggestionsHtml")->as_str()=="<div>Google</div>");
    o.provider="openai";
    r=grounded_web_search(o,"x","",5,nullptr,transport);
    assert(!r.get("ok")->as_bool() && calls==2); // explicit missing key: no cross-provider request
    o.openai_key="secret-openai";
    for (const char* bad : {"{}", "not JSON", R"({"status":"incomplete"})",
         R"({"status":"completed","output":[{"type":"message","content":[{"type":"output_text","text":"invented"}]}]})"}) {
        r=grounded_web_search(o,"x","",5,nullptr,[&](const auto&){ return response(bad); });
        assert(!r.get("ok")->as_bool() && !r.get("answer"));
    }
    // A cited hallucination without a completed search is not accepted.
    Value root; assert(json::Parser::parse(oa,root));
    root["output"].arr_val.erase(root["output"].arr_val.begin());
    r=grounded_web_search(o,"x","",5,nullptr,[&](const auto&){return response(root.dump());});
    assert(!r.get("ok")->as_bool());
    for (int status : {401,403,429,500}) {
        r=grounded_web_search(o,"x","",5,nullptr,[&](const auto&){return response("secret-openai secret-google",status);});
        assert(!r.get("ok")->as_bool() && r.dump().find("secret-")==std::string::npos);
    }
    std::atomic<bool> abort{true};
    r=grounded_web_search(o,"x","",5,&abort,transport);
    assert(!r.get("ok")->as_bool() && calls==2);
    abort.store(false);
    r=grounded_web_search(o,"x","",5,&abort,[&](const auto& req){
        assert(req.abort_req==&abort); abort.store(true); return response(oa);
    });
    assert(!r.get("ok")->as_bool() && !r.get("answer"));
    std::cout << "grounded search: provider selection, credentials, citations, errors and cancellation OK\n";
}
