// The live model: one HTTPS request per look, through WinHTTP.
#include "molt/observer.hpp"
#define MOLT_NO_MAIN
#include "molt/sdk.hpp"

#include "embedded.hpp"
#include "json.hpp"
#include "process.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <memory>
#include <stdexcept>

namespace molt {
namespace {

struct Handle {
    HINTERNET h;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
};

[[noreturn]] void fail(const char* what) {
    throw std::runtime_error(std::string(what) + " (error " + std::to_string(GetLastError()) + ")");
}

std::string post(const std::string& url, const std::string& headers, const std::string& body, std::stop_token stop) {
    std::wstring wide = widen(url);
    URL_COMPONENTS parts{sizeof parts};
    wchar_t host[256];
    parts.lpszHostName = host;
    parts.dwHostNameLength = DWORD(std::size(host));
    parts.dwUrlPathLength = DWORD(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) throw std::runtime_error("MOLT_BASE_URL isn't a valid URL");
    bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring_view name = host;
    if (!secure && name != L"localhost" && name != L"127.0.0.1" && name != L"[::1]")
        throw std::runtime_error("MOLT_BASE_URL must use https unless it is on this machine");

    // One session for the whole run, so a look soon after another skips the TLS handshake.
    static const HINTERNET session = WinHttpOpen(L"molt", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!session) fail("could not start WinHTTP");
    WinHttpSetTimeouts(session, 5'000, 5'000, 30'000, 120'000);
    Handle connection{WinHttpConnect(session, host, parts.nPort, 0)};
    if (!connection.h) fail("could not connect to the model");
    HINTERNET request = WinHttpOpenRequest(connection.h, L"POST", parts.lpszUrlPath, nullptr, nullptr, nullptr, secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request) fail("could not connect to the model");

    // Closing the handle is how WinHTTP aborts a blocking call, so whoever gets here first closes it.
    std::atomic<HINTERNET> owned{request};
    auto close = [&owned] { if (HINTERNET h = owned.exchange(nullptr)) WinHttpCloseHandle(h); };
    struct Closer { decltype(close)& run; ~Closer() { run(); } } closer{close};
    std::stop_callback cancel(stop, close);

    DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;  // the key goes to this host and no other
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
    std::wstring wide_headers = widen(headers);
    if (!WinHttpSendRequest(request, wide_headers.c_str(), DWORD(-1), const_cast<char*>(body.data()), DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(request, nullptr))
        fail("could not reach the model");

    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
    std::string reply;
    for (char buffer[16384]; reply.size() < (8u << 20);) {
        DWORD n = 0;
        if (!WinHttpReadData(request, buffer, sizeof buffer, &n)) fail("lost the connection to the model");
        if (!n) break;
        reply.append(buffer, n);
    }
    if (status != 200) {
        json::Value v;
        json::parse(reply, v);
        std::string why = v["error"]["message"].string;
        throw std::runtime_error("the model answered " + std::to_string(status) + (why.empty() ? "" : ": " + why));
    }
    return reply;
}

std::string system_prompt() {
    std::string prompt(embedded::evolve_prompt());
    constexpr std::string_view slot = "{{SDK}}";
    if (size_t at = prompt.find(slot); at != prompt.npos) prompt.replace(at, slot.size(), embedded::sdk());
    return prompt;
}

std::string user_prompt(const Habit& habit) {
    std::string text = "<brain>\n" + habit.source + "</brain>\n\n<notes>\n" + habit.notes + "\n</notes>\n\n<entries>\n";
    // What the SDK will hand its code for these notes, so it doesn't have to guess.
    Context notes{habit.notes};
    for (auto& e : entries(notes)) {
        if (e.numbers.empty() && e.date.empty()) continue;
        text += "name " + json::quote(e.name);
        for (auto& n : e.numbers) text += " {" + format_number(n.value) + ", " + json::quote(n.unit) + "}";
        text += (e.date.empty() ? "" : " date " + e.date) + '\n';
    }
    text += "</entries>\n\n<recent_actions>\n";
    for (auto& a : habit.actions) text += "- " + a + '\n';
    text += "</recent_actions>\n\n<rejected>\n";
    for (auto& r : habit.rejected) text += "- " + r + '\n';
    text += "</rejected>\n";
    if (!habit.error.empty())
        text += "\nYour last reply was this file:\n<attempt>\n" + habit.attempt + "</attempt>\n\nIt failed:\n<error>\n" + habit.error +
                "</error>\n\nReply again in the same format with the corrected card, or NO_OP.\n";
    return text;
}

struct Config {
    std::string key, url, model;
    bool anthropic = true, tuned = false, openrouter = false;
    std::shared_ptr<std::atomic<bool>> must_reason = std::make_shared<std::atomic<bool>>(false);  // learned from the first refusal
};

std::string ask(const Config& c, const std::string& system, const std::string& user, std::stop_token stop) {
    // A card is 300 to 900 tokens. The rest is for models that insist on reasoning first.
    std::string headers = "content-type: application/json\r\n", body = "{\"model\":" + json::quote(c.model) + ",\"max_tokens\":4000";
    json::Value v;
    if (c.anthropic) {
        headers += "anthropic-version: 2026-10-21\r\nx-api-key: " + c.key + "\r\n";
        // The system prompt never changes, so it is worth caching between looks.
        body += ",\"system\":[{\"type\":\"text\",\"text\":" + json::quote(system) +
                ",\"cache_control\":{\"type\":\"ephemeral\"}}],\"messages\":[{\"role\":\"user\",\"content\":" + json::quote(user) + "}]";
        if (c.tuned) body += ",\"output_config\":{\"effort\":\"low\"}";  // not every model MOLT_MODEL can name takes this
        if (!json::parse(post(c.url, headers, body + "}", stop), v)) throw std::runtime_error("the model's answer wasn't JSON");
        std::string reason = v["stop_reason"].string, text;
        if (reason == "refusal") return "NO_OP";
        if (reason == "max_tokens") throw std::runtime_error("the model's answer was cut off");
        for (auto& block : v["content"].items) if (block["type"].string == "text") text += block["text"].string;
        return text;
    }
    if (!c.key.empty()) headers += "authorization: Bearer " + c.key + "\r\n";
    std::string instructions = json::quote(system);
    if (c.openrouter) instructions = "[{\"type\":\"text\",\"text\":" + instructions + ",\"cache_control\":{\"type\":\"ephemeral\"}}]";
    body += ",\"messages\":[{\"role\":\"system\",\"content\":" + instructions + "},{\"role\":\"user\",\"content\":" + json::quote(user) + "}]";
    // Hidden reasoning is most of the wait, and the prompt asks for a short visible plan instead.
    // OpenRouter has one switch for every model. Those that insist on reasoning say so, and get as little as possible.
    auto send = [&] {
        std::string reasoning = !c.openrouter ? "" : *c.must_reason ? ",\"reasoning\":{\"effort\":\"low\"}" : ",\"reasoning\":{\"enabled\":false}";
        return post(c.url, headers, body + reasoning + "}", stop);
    };
    std::string reply;
    try {
        reply = send();
    } catch (const std::runtime_error& e) {
        if (!c.openrouter || *c.must_reason || !std::string_view(e.what()).contains("easoning")) throw;
        *c.must_reason = true;
        reply = send();
    }
    if (!json::parse(reply, v)) throw std::runtime_error("the model's answer wasn't JSON");
    auto& choice = v["choices"][0];
    if (choice["finish_reason"].string == "length") throw std::runtime_error("the model's answer was cut off");
    return choice["message"]["content"].string;
}

}  // namespace

Model model_from_environment() {
    Config c{environment(L"MOLT_API_KEY"), environment(L"MOLT_BASE_URL"), environment(L"MOLT_MODEL")};
    if (c.key.empty() && c.url.empty()) return {};
    if (c.key.find_first_of("\r\n") != c.key.npos) throw std::runtime_error("MOLT_API_KEY contains a line break");
    while (c.url.ends_with('/')) c.url.pop_back();

    if (c.url.empty() && c.key.starts_with("sk-or-")) c.url = "https://openrouter.ai/api/v1";

    // A key that says whose it is decides, so it never goes to another company.
    bool not_anthropics = c.key.starts_with("sk-") && !c.key.starts_with("sk-ant");
    c.anthropic = c.url.empty() ? !not_anthropics && (c.key.starts_with("sk-ant") || c.model.empty() || c.model.starts_with("claude"))
                                : c.url.contains("anthropic") || c.url.ends_with("/messages");
    if (c.model.empty()) {
        if (!c.anthropic) throw std::runtime_error("Set MOLT_MODEL to the model to use. Only Anthropic's API has a default");
        c.model = "claude-opus-5-5";
        c.tuned = true;
    }
    c.openrouter = c.url.starts_with("https://openrouter.ai/");
    if (c.anthropic) {
        if (c.url.empty()) c.url = "https://api.anthropic.com";
        if (!c.url.ends_with("/messages")) c.url += c.url.ends_with("/v1") ? "/messages" : "/v1/messages";
    } else {
        if (c.url.empty()) c.url = "https://api.openai.com/v1";
        if (!c.url.ends_with("/chat/completions")) c.url += "/chat/completions";
    }
    return [c, system = system_prompt()](const Habit& habit, std::stop_token stop) { return ask(c, system, user_prompt(habit), stop); };
}

}  // namespace molt
