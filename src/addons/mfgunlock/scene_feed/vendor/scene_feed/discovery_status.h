#pragma once
// discovery.1 (V1.8): the game card's fields in the status file (discovery.cpp StatusJson, patcher.cpp).
//
// The status file is one flat object: the menu's reader (ui_status_json.h CompleteObject) takes strings, numbers,
// booleans and nulls only, and turns down the whole status at any nested object or array. discovery.1 wrote its card
// as a "discovery":{...} object, so every status was turned down and the menu waited for one forever (KSP2, gameinputs.3,
// 5 Dec: "the ui doesnt show anything"). The fields are flat keys with a "discovery" prefix.
#include <string>

namespace scene_feed::discovery
{
struct StatusFields
{
    std::string engine, engineName, version, flavour, pipeline, confidence, store, wayIn, api, feed;
    bool tested = false;
    unsigned swapChains = 0;
};

// Printable ASCII only, quotes and backslashes escaped: no control character or code unit the reader turns down.
inline std::string StatusEscape(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text)
    {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) >= 32 && static_cast<unsigned char>(c) < 127) out.push_back(c);
    }
    return out;
}

// ",\"discoveryEngine\":...": to go before the status object's closing brace.
inline std::string StatusText(const StatusFields& f)
{
    const auto text = [](const char* key, const std::string& value) {
        return std::string(",\"") + key + "\":\"" + StatusEscape(value) + "\"";
    };
    return text("discoveryEngine", f.engine) + text("discoveryEngineName", f.engineName) + text("discoveryVersion", f.version)
        + text("discoveryFlavour", f.flavour) + text("discoveryPipeline", f.pipeline) + text("discoveryConfidence", f.confidence)
        + ",\"discoveryTestedWithSceneFeed\":" + (f.tested ? "true" : "false") + text("discoveryStore", f.store)
        + text("discoveryWayIn", f.wayIn) + text("discoveryApi", f.api) + text("discoveryFeed", f.feed)
        + ",\"discoverySwapChains\":" + std::to_string(f.swapChains);
}
}
