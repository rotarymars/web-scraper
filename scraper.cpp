/*
 * Web Scraper - Iterative URL crawler with linear-scan link extraction
 *
 * Prerequisites (Ubuntu/Debian):
 *   sudo apt-get install libcurl4-openssl-dev libzip-dev
 *
 * Build:
 *   g++ -std=c++23 -O2 -Wall -pthread scraper.cpp -lcurl -lzip -o scraper
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <deque>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include <curl/curl.h>

#include "progress_bar.hpp"
#include "url_store.hpp"

namespace fs = std::filesystem;
using UrlSet = std::unordered_set<std::string>;

// ── Constants ─────────────────────────────────────────────────────────────────

static constexpr double DEFAULT_MAX_EXECUTION_TIME = 12600.0; // 3.5 hours

static const fs::path   STATE_DIR       {"state"};
static const fs::path   STATE_FILE      = STATE_DIR / "scraper_state.dat";
// All crawl state lives here as immutable zipped chunks (see url_store.hpp).
static const fs::path   URLS_DIR        {"urls"};
// New discoveries are crawlable in the same run, but only up to this many are
// held in memory at once; the rest are persisted for a later run.
static constexpr std::size_t MAX_INFLIGHT_WORK = 200000;
static const std::string USER_AGENT =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
    "AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/58.0.3029.110 Safari/537.3";

// Version written to the state file.  Files without a state_version line were
// written by the old 32-bit counters (see readState()).
static constexpr int STATE_VERSION = 2;

// The old state file kept urls_found in a signed 32-bit int, which wrapped, so
// a legacy value is only the low 32 bits of the real count.  The repository's
// history of state/scraper_state.dat shows the crawl's counter passing 2^31 on
// 2026-09-27 (going negative) and 2^32 on 2026-12-03, at about this many pages
// scraped -- far more than any other crawl a legacy file could come from.
// Applied once: the new state file stores 64 bits.
static constexpr std::int64_t LEGACY_URLS_FOUND_WRAPPED_AT_PAGES = 40'150'000;


// ── Thread pool ───────────────────────────────────────────────────────────────

class ThreadPool {
public:
    explicit ThreadPool(size_t n) {
        for (size_t i = 0; i < n; ++i)
            workers_.emplace_back([this] { loop(); });
    }
    ~ThreadPool() {
        { std::unique_lock lk(mu_); stop_ = true; }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }

    /// Queue `f` to run on a worker.  `f` must not throw.
    void post(std::function<void()> f) {
        { std::unique_lock lk(mu_); tasks_.push(std::move(f)); }
        cv_.notify_one();
    }

private:
    void loop() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task();
        }
    }

    std::vector<std::thread>            workers_;
    std::queue<std::function<void()>>   tasks_;
    std::mutex                          mu_;
    std::condition_variable             cv_;
    bool                                stop_ = false;
};

// State file format (state/scraper_state.dat):
//   One "key value" pair per line.
//
//   start_url      <url>
//   pages_scraped  <int64>
//   urls_found     <int64>
//   elapsed_time   <double>
//   state_version  2
//
// Full URL state lives in urls/ as immutable zip chunks (see url_store.hpp).

// ── URL utilities ─────────────────────────────────────────────────────────────

/// Returns true iff `url` has a lowercase http:// or https:// scheme and a
/// non-empty hostname.  Rejects "Https://...", "http:///path", etc.
static bool isValidHttpUrl(const std::string& url) {
    const bool isHttp  = url.size() > 7 && url.compare(0, 7,  "http://")  == 0;
    const bool isHttps = url.size() > 8 && url.compare(0, 8,  "https://") == 0;
    if (!isHttp && !isHttps) return false;
    const size_t hostStart = isHttps ? 8 : 7;
    const size_t hostEnd   = url.find('/', hostStart);
    const size_t hostLen   = (hostEnd == std::string::npos)
                             ? url.size() - hostStart
                             : hostEnd - hostStart;
    // Also reject query-only hosts like "http://?foo" (hostLen==0 after '?')
    return hostLen > 0 && url[hostStart] != '?' && url[hostStart] != '#';
}

/// Lowercases the URL scheme (the text before "://"), e.g. "Https://" → "https://".
static std::string normalizeScheme(std::string url) {
    const size_t colonPos = url.find("://");
    if (colonPos == std::string::npos) return url;
    for (size_t i = 0; i < colonPos; ++i)
        url[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(url[i])));
    return url;
}

static std::string resolveUrl(const std::string& base, const std::string& rel) {
    if (rel.empty()) return "";

    // Already absolute – normalise scheme to lowercase and validate
    {
        std::string norm = normalizeScheme(rel);
        if (norm.size() >= 7 &&
            (norm.compare(0, 7, "http://") == 0 || norm.compare(0, 8, "https://") == 0))
            return isValidHttpUrl(norm) ? norm : "";
    }

    // Skip fragment-only, query-only, and non-http schemes (mailto:, javascript:, data:…)
    if (rel[0] == '#' || rel[0] == '?') return "";
    auto colon = rel.find(':');
    auto slash  = rel.find('/');
    if (colon != std::string::npos && (slash == std::string::npos || colon < slash))
        return "";

    // Extract scheme + host from base
    size_t schemeEnd = base.find("://");
    if (schemeEnd == std::string::npos) return "";
    const std::string scheme    = base.substr(0, schemeEnd);
    size_t            hostStart = schemeEnd + 3;
    size_t            hostEnd   = base.find('/', hostStart);
    const std::string host      = (hostEnd == std::string::npos)
                                  ? base.substr(hostStart)
                                  : base.substr(hostStart, hostEnd - hostStart);

    // Reject base URLs with an empty hostname (e.g. "http:///path")
    if (host.empty()) return "";

    // Protocol-relative  //host/path
    if (rel.size() >= 2 && rel.substr(0, 2) == "//")
        return scheme + ":" + rel;

    // Root-relative  /path
    if (rel[0] == '/')
        return scheme + "://" + host + rel;

    // Relative path – resolve against base directory
    std::string basePath = (hostEnd == std::string::npos) ? "/" : base.substr(hostEnd);
    for (char c : {'?', '#'}) {
        auto pos = basePath.find(c);
        if (pos != std::string::npos) basePath = basePath.substr(0, pos);
    }
    size_t lastSlash = basePath.rfind('/');
    std::string dir  = (lastSlash == std::string::npos) ? "/" : basePath.substr(0, lastSlash + 1);
    return scheme + "://" + host + dir + rel;
}

// Case-insensitive check that `hay` contains `needle` at `pos`.
// `needle` must be lowercase.
static bool matchesAt(std::string_view hay, std::size_t pos, std::string_view needle) {
    if (pos + needle.size() > hay.size()) return false;
    for (std::size_t i = 0; i < needle.size(); ++i) {
        char a = hay[pos + i], b = needle[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

// ── HTML character references in URLs ────────────────────────────────────────
//
// Markup escapes '&' in links as "&amp;", so the href in
//   <a href="/list?a=1&amp;b=2">
// is the URL "/list?a=1&b=2".  Taking it literally requests a different URL;
// worse, a server that echoes the request back into its links escapes the
// literal "&amp;" again, so every hop mints a new "&amp;amp;amp;..." variant
// of the same page that dedup can never catch (a spider trap).  Links are
// therefore decoded the way a browser does.  Only references to ASCII
// characters are decoded; a non-ASCII one is left as written, as before.

/// Value of the character reference body `ref` ("amp", "#38", "#x26"), or -1.
static int charRefValue(std::string_view ref) {
    if (ref == "amp"  || ref == "AMP")  return '&';
    if (ref == "quot" || ref == "QUOT") return '"';
    if (ref == "lt"   || ref == "LT")   return '<';
    if (ref == "gt"   || ref == "GT")   return '>';
    if (ref == "apos")                  return '\'';
    if (ref.size() < 2 || ref[0] != '#') return -1;

    const bool hex = ref[1] == 'x' || ref[1] == 'X';
    std::string_view digits = ref.substr(hex ? 2 : 1);
    if (digits.empty() || digits.size() > 6) return -1;
    int v = 0;
    for (char c : digits) {
        int d;
        if (c >= '0' && c <= '9')                d = c - '0';
        else if (hex && c >= 'a' && c <= 'f')    d = c - 'a' + 10;
        else if (hex && c >= 'A' && c <= 'F')    d = c - 'A' + 10;
        else return -1;
        v = v * (hex ? 16 : 10) + d;
    }
    return v;
}

/// Decode character references to printable ASCII, tab, LF and CR.
/// Anything else (other control characters, non-ASCII) stays as written.
static std::string decodeCharRefs(std::string_view s) {
    if (s.find('&') == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == '&') {
            // The longest reference decoded is "&#x0000XX;": look no further,
            // so a run of bare '&'s costs linear time, not quadratic.
            const std::size_t semi = s.substr(0, i + 10).find(';', i + 1);
            if (semi != std::string_view::npos) {
                const int v = charRefValue(s.substr(i + 1, semi - i - 1));
                if ((v >= 0x20 && v < 0x7F) || v == '\t' || v == '\n' || v == '\r') {
                    out.push_back(static_cast<char>(v));
                    i = semi + 1;
                    continue;
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

/// Clean an href/src attribute value the way a browser does before parsing it
/// as a URL: decode character references, strip leading and trailing
/// whitespace/control characters, and drop every tab, LF and CR.
///
/// Dropping line breaks also keeps the store intact: a URL containing a raw
/// newline would be written to a chunk as two lines and read back as two
/// different (bogus) URLs.
static std::string cleanAttributeUrl(std::string_view raw) {
    std::string v = decodeCharRefs(raw);
    std::size_t b = 0, e = v.size();
    while (b < e && static_cast<unsigned char>(v[b])     <= 0x20) ++b;
    while (e > b && static_cast<unsigned char>(v[e - 1]) <= 0x20) --e;
    std::string out;
    out.reserve(e - b);
    for (std::size_t i = b; i < e; ++i)
        if (v[i] != '\t' && v[i] != '\n' && v[i] != '\r') out.push_back(v[i]);
    return out;
}

// URL extraction is a hand-written linear scan rather than std::regex.
//
// libstdc++'s std::regex recurses once per character while matching, so a
// single match longer than ~100k blows the stack and kills the process with
// SIGSEGV -- which is exactly how a CI run died on a page with an enormous
// quoted attribute.  Bounding the *input* cannot fix it either: the href
// pattern's [^"']+ accepts whitespace, so only a quote terminates a match and
// injecting one would corrupt the markup.  A scanner has no recursion at all,
// takes an explicit length cap, and is considerably faster.
static UrlSet extractUrls(const std::string& raw, const std::string& baseUrl,
                          bool truncated = false) {
    UrlSet urls;

    // Non-ASCII and NUL bytes become spaces: the old icase regex passed them to
    // std::tolower as negative ints (undefined, and a SIGSEGV on glibc).  The
    // scanner does not need this, but it also keeps URLs plain ASCII.
    std::string html;
    html.reserve(raw.size());
    for (unsigned char c : raw)
        html += (c == 0 || c >= 0x80) ? ' ' : static_cast<char>(c);

    // Longest URL we will accept; anything longer is skipped, not truncated,
    // since a truncated URL is a different (and probably invalid) resource.
    static constexpr std::size_t MAX_URL_LEN = 8192;

    // ── href="..." / src="..." ───────────────────────────────────────────────
    for (std::string_view attr : {std::string_view("href="), std::string_view("src=")}) {
        for (std::size_t i = 0; i + attr.size() < html.size(); ++i) {
            if (!matchesAt(html, i, attr)) continue;
            std::size_t v = i + attr.size();
            if (v >= html.size()) break;
            char quote = html[v];
            if (quote != '"' && quote != '\'') continue;   // unquoted: skip
            std::size_t close = html.find(quote, v + 1);
            if (close == std::string::npos) continue;
            std::size_t len = close - v - 1;
            i = close;                                     // resume after the value
            if (len == 0 || len > MAX_URL_LEN) continue;
            std::string value    = cleanAttributeUrl(std::string_view(html).substr(v + 1, len));
            std::string resolved = resolveUrl(baseUrl, value);
            if (isValidHttpUrl(resolved)) urls.insert(std::move(resolved));
        }
    }

    // ── bare http(s):// URLs in the markup ───────────────────────────────────
    auto isTerminator = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '<' || c == '>' ||
               c == '"' || c == '\'' || c == '{' || c == '}' || c == '|' ||
               c == '\\' || c == '^' || c == '`' || c == '[' || c == ']';
    };
    // Trailing punctuation is usually prose, not part of the URL.
    auto isTrailingPunct = [](char c) {
        return c == '.' || c == ',' || c == ';' || c == ':' || c == '!' ||
               c == '?' || c == ')' || c == '\'' || c == '"';
    };
    // Escaped markup such as  &lt;a href=&quot;https://x/&quot;&gt;  ends a
    // URL exactly where the unescaped quote or bracket would have.
    auto isEscapedTerminator = [](std::string_view s, std::size_t pos) {
        for (std::string_view e : {"&quot;", "&lt;", "&gt;", "&#34;", "&#39;", "&#60;", "&#62;",
                                   "&#x22;", "&#x27;", "&#x3c;", "&#x3e;", "&apos;"})
            if (matchesAt(s, pos, e)) return true;
        return false;
    };
    const std::string_view view(html);
    for (std::size_t i = 0; i < html.size(); ++i) {
        if (html[i] != 'h' && html[i] != 'H') continue;
        std::size_t schemeLen = 0;
        if      (matchesAt(html, i, "http://"))  schemeLen = 7;
        else if (matchesAt(html, i, "https://")) schemeLen = 8;
        else continue;

        std::size_t j = i + schemeLen;
        while (j < html.size() && !isTerminator(html[j]) &&
               !(html[j] == '&' && isEscapedTerminator(view, j)))
            ++j;

        // A body cut off at MAX_BODY_BYTES may end mid-URL; that tail is not
        // the URL the page linked to.
        if (truncated && j == html.size()) break;

        std::size_t rawLen = j - i;
        if (rawLen <= schemeLen || rawLen > MAX_URL_LEN) { i = j; continue; }

        // Raw whitespace already ended the scan, so any tab/LF/CR here came
        // from a reference such as &#10;.  Drop it, as the attribute pass
        // does, so both passes agree on the URL.
        std::string u = decodeCharRefs(view.substr(i, rawLen));
        std::erase_if(u, [](char c) { return c == '\t' || c == '\n' || c == '\r'; });
        // A decoded reference may itself be a terminator (e.g. &#32;).
        std::size_t end = schemeLen;
        while (end < u.size() && !isTerminator(u[end])) ++end;
        while (end > schemeLen && isTrailingPunct(u[end - 1])) --end;
        if (end > schemeLen) {
            u.resize(end);
            u = normalizeScheme(std::move(u));
            if (isValidHttpUrl(u)) urls.insert(std::move(u));
        }
        i = j;                                             // resume past this URL
    }

    return urls;
}

// ── HTTP fetching ─────────────────────────────────────────────────────────────

/// Content types whose bodies cannot contain links worth following: images
/// (except SVG, which is XML and can link), audio, video, fonts and compressed
/// archives.  Their bodies are not downloaded; the URL is still recorded as
/// visited.
static bool isOpaqueBinaryType(std::string_view ct) {
    std::string t;
    for (char c : ct.substr(0, 64))
        t.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    auto starts = [&](std::string_view p) { return t.compare(0, p.size(), p) == 0; };
    if (starts("image/")) return !starts("image/svg");
    for (std::string_view p : {"video/", "audio/", "font/", "application/font-",
                               "application/x-font-", "application/vnd.ms-fontobject",
                               "application/zip", "application/gzip", "application/x-gzip",
                               "application/x-tar", "application/x-7z-compressed",
                               "application/x-rar", "application/vnd.rar",
                               "application/x-bzip2", "application/x-xz", "application/zstd"})
        if (starts(p)) return true;
    return false;
}

// Largest response body kept in memory.  Responses may arrive compressed, and
// a small compressed body can inflate to gigabytes within the timeout; past
// this size the transfer stops and links are taken from what arrived.
static constexpr std::size_t MAX_BODY_BYTES = 64u << 20;

struct FetchState {
    CURL*       curl = nullptr;
    std::string body;
    std::string skippedType;   // set when the body was refused
    bool        truncated = false;
};

static size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* st = static_cast<FetchState*>(userdata);
    // The type is known once the final response's headers have arrived.
    char* ct = nullptr;
    if (curl_easy_getinfo(st->curl, CURLINFO_CONTENT_TYPE, &ct) == CURLE_OK && ct &&
        isOpaqueBinaryType(ct)) {
        st->skippedType = ct;
        return 0;   // abort the transfer
    }
    const std::size_t n = size * nmemb;
    if (st->body.size() + n > MAX_BODY_BYTES) {
        st->body.append(ptr, MAX_BODY_BYTES - st->body.size());
        st->truncated = true;
        return 0;   // abort the transfer
    }
    st->body.append(ptr, n);
    return n;
}

/// One libcurl handle per worker thread, reused for every fetch so that
/// connections, DNS lookups and TLS sessions are kept between requests to the
/// same host instead of being rebuilt from scratch each time.
struct ThreadCurl {
    CURL* h = curl_easy_init();
    ~ThreadCurl() { if (h) curl_easy_cleanup(h); }
};

struct FetchOutcome {
    std::string body;          // empty on error
    std::string skippedType;   // non-empty when the body was not downloaded
    bool        truncated = false;   // body is the first MAX_BODY_BYTES only
};

static FetchOutcome fetchUrl(const std::string& url, long timeout = 10) {
    // Skip malformed, empty, or non-http(s) URLs before touching libcurl.
    if (!isValidHttpUrl(url)) return {};

    thread_local ThreadCurl tc;
    CURL* curl = tc.h;
    if (!curl) return {};

    // Reset every option to its default; the connection cache survives.
    curl_easy_reset(curl);

    FetchState st;
    st.curl = curl;
    curl_easy_setopt(curl, CURLOPT_URL,            url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT,      USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,        timeout);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,  curlWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,      &st);
    // Signals are not thread-safe; timeouts must not rely on them.
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL,       1L);
    // Accept every encoding libcurl can decode (gzip, br, zstd...): the body
    // handed to us is identical, it just crosses the network compressed.
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    CURLcode res = curl_easy_perform(curl);

    if (!st.skippedType.empty()) return {"", std::move(st.skippedType)};
    if (st.truncated) {
        std::string msg = "    Body of " + url + " exceeds " + std::to_string(MAX_BODY_BYTES >> 20) +
                          " MB; using the first " + std::to_string(MAX_BODY_BYTES >> 20) + " MB\n";
        std::cerr << msg;
        return {std::move(st.body), "", true};
    }
    if (res != CURLE_OK) {
        std::string msg = "    Error fetching " + url + ": " + curl_easy_strerror(res) + '\n';
        std::cerr << msg;
        return {};
    }
    return {std::move(st.body), ""};
}

// ── Crawl pipeline ────────────────────────────────────────────────────────────

struct FetchResult {
    std::string url;
    UrlSet      found;
    std::string skippedType;
};

/// Finished fetches, handed from the workers to the main thread.
class ResultQueue {
public:
    void push(FetchResult r) {
        { std::lock_guard lk(mu_); q_.push_back(std::move(r)); }
        cv_.notify_one();
    }
    FetchResult pop() {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [this] { return !q_.empty(); });
        FetchResult r = std::move(q_.front());
        q_.pop_front();
        return r;
    }

private:
    std::mutex              mu_;
    std::condition_variable cv_;
    std::deque<FetchResult> q_;
};

// ── Scraper ───────────────────────────────────────────────────────────────────

struct ScrapeResult {
    std::string  startUrl;
    double       totalTime     = 0.0;
    std::int64_t pagesScraped  = 0;
    std::int64_t urlsFound     = 0;
    size_t       visitedCount  = 0;
    size_t       queueRemaining = 0;
};

static ScrapeResult scrape(const std::string& startUrl, std::int64_t maxPages,
                           bool resume, int numWorkers, double maxSeconds) {
    // For fresh starts, discard the entire chunk store.
    if (!resume) {
        std::error_code ec;
        fs::remove_all(URLS_DIR, ec);
    }

    // Load every committed chunk.  This rebuilds the dedup tables from the
    // repository itself -- there is no database and no cache to restore.
    auto tLoad = std::chrono::steady_clock::now();
    UrlStore store(URLS_DIR);
    double loadSecs = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - tLoad).count();
    std::cout << "Loaded URL store in " << loadSecs << "s: "
              << store.visitedCount() << " visited, "
              << store.pendingCount() << " pending ("
              << store.queueChunksWithPending() << " queue chunks with pending URLs)\n";

    std::int64_t pagesScraped    = 0;
    std::int64_t urlsFound       = 0;
    double       originalElapsed = 0.0;
    std::string  actualStartUrl  = startUrl;
    size_t       visitedCount    = store.visitedCount();

    if (resume) {
        if (fs::exists(STATE_FILE)) {
            std::ifstream sf(STATE_FILE);
            if (!sf) throw std::runtime_error("cannot open state file");

            std::cout << "Resuming from saved state: " << STATE_FILE << '\n'
                      << std::string(80, '-') << '\n';

            int stateVersion = 1;
            std::string line;
            while (std::getline(sf, line)) {
                if (line.empty()) continue;
                auto sp = line.find(' ');
                if (sp == std::string::npos) continue;
                std::string key = line.substr(0, sp);
                std::string val = line.substr(sp + 1);
                try {
                    if      (key == "start_url")     actualStartUrl  = val;
                    else if (key == "pages_scraped") pagesScraped    = std::stoll(val);
                    else if (key == "urls_found")    urlsFound       = std::stoll(val);
                    else if (key == "elapsed_time")  originalElapsed = std::stod(val);
                    else if (key == "state_version") stateVersion    = std::stoi(val);
                } catch (const std::exception& e) {
                    std::cerr << "  Warning: bad value for key '" << key
                              << "': " << e.what() << " (skipping)\n";
                }
            }
            if (stateVersion < 2) {
                // Written by the 32-bit counters; recover the real count.
                std::int64_t fixed = static_cast<std::uint32_t>(urlsFound);
                if (pagesScraped >= LEGACY_URLS_FOUND_WRAPPED_AT_PAGES) fixed += std::int64_t{1} << 32;
                if (fixed != urlsFound) {
                    std::cout << "  Legacy state file: urls_found " << urlsFound
                              << " was a wrapped 32-bit counter; corrected to " << fixed << '\n';
                    urlsFound = fixed;
                }
            }

            // Saturate rather than overflow on an absurd --max-pages.
            const std::int64_t room = INT64_MAX - std::max<std::int64_t>(pagesScraped, 0);
            maxPages = (maxPages > room) ? INT64_MAX : pagesScraped + maxPages;
            std::cout << "  Previous start URL: "    << actualStartUrl << '\n'
                      << "  Pages already scraped: " << pagesScraped   << '\n'
                      << "  URLs visited: "          << visitedCount   << '\n'
                      << "  Will scrape up to " << maxPages
                      << " total pages (continuing from " << pagesScraped << ")\n";
        } else {
            std::cout << "No saved state found. Starting fresh...\n";
            if (!startUrl.empty()) store.addDiscovered(startUrl);
        }
    } else {
        store.addDiscovered(startUrl);
    }

    // Nothing pending and nothing known about the start URL means the store was
    // lost (or this is a first run); re-seed so the crawl can make progress.
    if (store.pendingCount() == 0 && !actualStartUrl.empty()
        && !store.isKnown(actualStartUrl)) {
        std::cout << "\nNothing pending and the start URL is unknown; re-seeding from: "
                  << actualStartUrl << '\n' << std::string(80, '-') << '\n';
        store.addDiscovered(actualStartUrl);
    }

    auto sessionStart = std::chrono::steady_clock::now();

    auto elapsed = [&] {
        return std::chrono::duration<double>(
            std::chrono::steady_clock::now() - sessionStart).count();
    };

    double maxH = maxSeconds / 3600.0;
    std::cout << "Starting web scraper from: " << actualStartUrl << '\n'
              << "Max execution time: " << static_cast<int>(maxSeconds)
              << " seconds (" << maxH << " hour" << (maxH != 1.0 ? "s" : "") << ")\n"
              << "Max pages: " << maxPages << '\n'
              << std::string(80, '-') << '\n';

    // A resume can land on an empty queue in two very different situations:
    //
    //   1. The URL database was lost (e.g. a CI cache miss) while the metadata
    //      state file survived.  Nothing is known about the start URL, so we
    //      re-seed it and the crawl restarts instead of idling forever.
    //   2. The crawl genuinely exhausted every URL reachable from the start URL,
    //      in which case the start URL is already recorded and we only warn.

    // Declared before the pool so it outlives every worker task.
    ResultQueue results;
    ThreadPool  pool(static_cast<size_t>(numWorkers));

    const std::int64_t runStart  = pagesScraped;
    const std::int64_t runTarget = maxPages - runStart;
    ProgressBar pbar(static_cast<std::size_t>(std::max<std::int64_t>(runTarget, 0)), "Scraping");

    // Work waiting to be crawled in this run.  Pending URLs stream in from the
    // committed chunks one chunk at a time, so the full frontier (tens of
    // millions) never sits in memory; newly discovered URLs join the back.
    std::deque<std::string> work;
    bool limitHit = false;

    // Seed/re-seed URLs added above live only in the store's pending-write
    // buffer, which forEachPending cannot see (it reads committed chunks).
    // Prime the work queue with them or a first run would crawl nothing.
    for (const auto& u : store.newlyQueued()) work.push_back(u);

    auto limitsReached = [&] {
        if (elapsed() > maxSeconds) {
            std::cout << "\nSession execution time limit reached (" << elapsed() << " seconds)\n";
            return true;
        }
        if (pagesScraped >= maxPages) {
            std::cout << "\nMax pages limit reached (" << pagesScraped << " pages)\n";
            return true;
        }
        return false;
    };

    // ── Fetch pipeline ───────────────────────────────────────────────────────
    //
    // Up to numWorkers fetches are in flight at all times: as soon as one
    // finishes, the next URL starts.  (Fetching in lockstep batches instead
    // left every worker idle until the slowest page of its batch -- often a
    // 10 s timeout -- had finished.)  Results are applied to the store on this
    // thread only, so the store needs no locking.
    std::size_t inFlight = 0;
    UrlSet      inFlightUrls;

    auto mayStartMore = [&] {
        return elapsed() <= maxSeconds &&
               pagesScraped + static_cast<std::int64_t>(inFlight) < maxPages;
    };

    auto dispatch = [&] {
        while (inFlight < static_cast<std::size_t>(numWorkers) && !work.empty() && mayStartMore()) {
            std::string url = std::move(work.front());
            work.pop_front();
            if (store.isVisited(url)) continue;        // already done in an earlier run
            if (!inFlightUrls.insert(url).second) continue;   // being fetched right now
            ++inFlight;
            pool.post([&results, u = std::move(url)]() mutable {
                FetchResult r;
                try {
                    FetchOutcome o = fetchUrl(u);
                    if (!o.body.empty()) r.found = extractUrls(o.body, u, o.truncated);
                    r.skippedType = std::move(o.skippedType);
                } catch (const std::exception& e) {
                    std::cerr << "    Error processing " + u + ": " + e.what() + '\n';
                }
                r.url = std::move(u);
                results.push(std::move(r));
            });
        }
    };

    auto process = [&](FetchResult r) {
        --inFlight;
        inFlightUrls.erase(r.url);
        store.markVisited(r.url);
        ++pagesScraped;
        ++visitedCount;

        double totalElapsed = originalElapsed + elapsed();
        std::cout << '[' << pagesScraped << "] Scraped: " << r.url << '\n';
        if (!r.skippedType.empty())
            std::cout << "  Body not downloaded (" << r.skippedType << ")\n";

        urlsFound += static_cast<std::int64_t>(r.found.size());
        size_t newCount = 0;
        for (const auto& u : r.found) {
            if (store.addDiscovered(u)) {
                ++newCount;
                // Persisted regardless; only queue it in memory while the
                // in-flight buffer is small, so RAM stays bounded.
                if (work.size() < MAX_INFLIGHT_WORK) work.push_back(u);
            }
        }
        std::cout << "  Found " << r.found.size() << " URLs (" << newCount << " new)\n"
                  << "  In-flight queue: " << work.size()
                  << ", Visited: " << visitedCount << '\n'
                  << "  Elapsed time: " << totalElapsed << "s\n";

        pbar.update(static_cast<std::size_t>(pagesScraped - runStart));
    };

    // Apply up to `n` finished fetches, keeping the workers busy throughout.
    auto pump = [&](std::size_t n) {
        for (std::size_t done = 0; done < n; ++done) {
            dispatch();
            if (inFlight == 0) break;
            process(results.pop());
        }
        dispatch();
    };

    const auto batch = static_cast<std::size_t>(numWorkers);

    // Pass 1: drain the committed backlog, crawling as it streams in.  One
    // backlog URL joins the queue per `batch` pages crawled, as before.
    store.forEachPending([&](const std::string& u) {
        work.push_back(u);
        if (work.size() >= batch) {
            pump(batch);
            if (limitsReached()) { limitHit = true; return false; }
        }
        return true;
    });

    // Pass 2: whatever is left in memory, including this run's discoveries.
    while (!limitHit && (!work.empty() || inFlight > 0)) {
        pump(batch);
        if (limitsReached()) { limitHit = true; break; }
    }

    // Fetches already started are finished and recorded, never thrown away.
    while (inFlight > 0) process(results.pop());

    pbar.finish(static_cast<std::size_t>(pagesScraped - runStart));

    double totalTime = originalElapsed + elapsed();

    // Persist this run's discoveries and crawled URLs as brand-new chunks.
    // Existing chunks are never rewritten.
    // Read the counters before flush(), which clears the pending buffers.
    const size_t wroteVisited = store.newVisitedThisRun();
    const size_t wroteQueued  = store.newQueuedThisRun();
    store.flush();
    std::cout << "  Wrote " << wroteVisited << " newly visited and "
              << wroteQueued << " newly queued URLs\n";
    size_t finalQueueSize = store.pendingCount();

    // Write metadata state file.
    // The full URL state lives in the zipped chunks written by store.flush().
    {
        fs::create_directories(STATE_DIR);
        std::ofstream f(STATE_FILE);
        if (!f) throw std::runtime_error("cannot write state file");
        f << "start_url "     << actualStartUrl << '\n'
          << "pages_scraped " << pagesScraped   << '\n'
          << "urls_found "    << urlsFound      << '\n'
          << "elapsed_time "  << std::fixed     << totalTime << '\n'
          << "state_version " << STATE_VERSION  << '\n';
        std::cout << "  Metadata saved to " << STATE_FILE << '\n';
    }

    std::cout << std::string(80, '-') << '\n'
              << "Scraping completed!\n"
              << "Total time: "              << totalTime      << " seconds\n"
              << "Pages scraped: "           << pagesScraped   << '\n'
              << "Total URLs found: "        << urlsFound      << '\n'
              << "Unique URLs visited: "     << visitedCount   << '\n'
              << "URLs remaining in queue: " << finalQueueSize << '\n';

    return {actualStartUrl, totalTime, pagesScraped, urlsFound,
            visitedCount, finalQueueSize};
}

// ── CLI ───────────────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    static const std::string WIKIPEDIA_URL =
        "https://en.wikipedia.org/wiki/Main_Page";

    std::vector<std::string> args(argv + 1, argv + argc);
    bool         resume     = false;
    bool         useWiki    = false;
    std::int64_t maxPages   = 100;
    int          numWorkers = 5;
    double       maxSeconds = DEFAULT_MAX_EXECUTION_TIME;
    std::string  startUrl;

    for (size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--resume") {
            resume = true;
        } else if (a == "--wikipedia" || a == "-w") {
            useWiki = true;
        } else if (a == "-h" || a == "--help") {
            std::cout <<
                "Usage: scraper [url|--wikipedia] [max_pages] [--resume] [--workers N]\n\n"
                "Arguments:\n"
                "  url               URL to start scraping from\n"
                "  --wikipedia, -w   Start scraping from Wikipedia main page\n"
                "  max_pages         Maximum number of pages to scrape (default: 100)\n"
                "  --resume          Resume from saved state\n"
                "  --workers N       Number of parallel fetch workers (default: 5)\n"
                "  --max-seconds N   Wall-clock budget for this run (default: 12600)\n"
                "  --help, -h        Show this help message\n\n"
                "Examples:\n"
                "  scraper --wikipedia 50\n"
                "  scraper --wikipedia --resume\n"
                "  scraper https://example.com 100\n"
                "  scraper https://example.com 50 --resume\n"
                "  scraper --resume\n";
            return 0;
        } else if (a == "--workers" && i + 1 < args.size()) {
            try { numWorkers = std::stoi(args[++i]); } catch (...) {}
        } else if (a == "--max-seconds" && i + 1 < args.size()) {
            try {
                double v = std::stod(args[++i]);
                if (v > 0) maxSeconds = v;
            } catch (...) {}
        } else if (!a.empty() && a[0] != '-') {
            bool isNumber = std::all_of(a.begin(), a.end(),
                                        [](unsigned char c) { return c >= '0' && c <= '9'; });
            if (isNumber) {
                try { maxPages = std::stoll(a); } catch (...) {}
            } else {
                startUrl = a;
            }
        }
    }
    numWorkers = std::max(numWorkers, 1);

    if (useWiki) {
        startUrl = WIKIPEDIA_URL;
        if (!resume) {
            std::cout << std::string(80, '=') << '\n'
                      << "Wikipedia Web Scraper\n"
                      << std::string(80, '=') << '\n'
                      << "Starting from: " << WIKIPEDIA_URL << "\n\n";
        }
    } else if (!resume) {
        if (startUrl.empty()) {
            std::cerr << "Usage: scraper [url|--wikipedia] [max_pages] [--resume]\n"
                         "Example: scraper https://example.com 50\n"
                         "Example: scraper --wikipedia 100\n"
                         "Example: scraper --resume\n\n"
                         "Use --help for more information\n";
            return 1;
        }
        if (startUrl.substr(0, 7) != "http://" && startUrl.substr(0, 8) != "https://") {
            std::cerr << "Error: URL must start with http:// or https://\n";
            return 1;
        }
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    auto result = scrape(startUrl, maxPages, resume, numWorkers, maxSeconds);

    curl_global_cleanup();

    {
        std::ofstream f("scraper_results.txt");
        f << "Web Scraper Results\n"
          << std::string(80, '=') << '\n'
          << "Start URL: "            << result.startUrl      << '\n'
          << "Total Time: "           << result.totalTime     << " seconds\n"
          << "Pages Scraped: "        << result.pagesScraped  << '\n'
          << "Total URLs Found: "     << result.urlsFound     << '\n'
          << "Unique URLs Visited: "  << result.visitedCount  << '\n';
    }

    std::cout << '\n' << std::string(80, '=') << '\n'
              << "Scraping Summary\n"
              << std::string(80, '=') << '\n'
              << "Start URL: "               << result.startUrl       << '\n'
              << "Pages scraped: "           << result.pagesScraped   << '\n'
              << "Total URLs found: "        << result.urlsFound      << '\n'
              << "Unique URLs visited: "     << result.visitedCount   << '\n'
              << "URLs remaining in queue: " << result.queueRemaining << '\n'
              << "Total time: "              << result.totalTime      << " seconds\n\n"
              << "Results saved to: scraper_results.txt\n"
              << "State saved to: "          << STATE_FILE            << "\n\n";

    if (useWiki)
        std::cout << "To resume scraping, run: scraper --wikipedia " << maxPages << " --resume\n";
    else
        std::cout << "To resume scraping, run: scraper --resume\n";

    std::cout << std::string(80, '=') << '\n';
    return 0;
}
