// Mark of Kri launcher: GitHub Releases check.
#include "launcher_update.h"
#include "launcher_core.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdlib>
#include <thread>
#include <utility>

namespace mokl
{
namespace
{
// ---------------------------------------------------------------------------------------------
// Versions
// ---------------------------------------------------------------------------------------------
std::vector<std::string> split(const std::string &s, char sep)
{
    std::vector<std::string> out(1);
    for (char c : s)
        if (c == sep)
            out.emplace_back();
        else
            out.back() += c;
    return out;
}
bool allDigits(const std::string &s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}
// Numbers of any length.
int compareNumbers(std::string a, std::string b)
{
    a.erase(0, std::min(a.find_first_not_of('0'), a.size()));
    b.erase(0, std::min(b.find_first_not_of('0'), b.size()));
    if (a.size() != b.size())
        return a.size() < b.size() ? -1 : 1;
    return a.compare(b);
}
struct Version
{
    std::vector<std::string> numbers, pre;
    bool ok = false;
};
Version parseVersion(std::string v)
{
    Version r;
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V'))
        v.erase(0, 1);
    v = v.substr(0, v.find('+'));
    const size_t dash = v.find('-');
    r.numbers = split(v.substr(0, dash), '.');
    if (dash != std::string::npos)
        r.pre = split(v.substr(dash + 1), '.');
    r.ok = std::all_of(r.numbers.begin(), r.numbers.end(), allDigits);
    return r;
}

// ---------------------------------------------------------------------------------------------
// JSON: just enough to read the releases list.
// ---------------------------------------------------------------------------------------------
class Json
{
public:
    explicit Json(const std::string &s) : m_s(s) {}
    bool failed = false;

    void ws()
    {
        while (m_i < m_s.size() && (m_s[m_i] == ' ' || m_s[m_i] == '\t' || m_s[m_i] == '\r' || m_s[m_i] == '\n'))
            ++m_i;
    }
    bool eat(char c)
    {
        ws();
        if (m_i < m_s.size() && m_s[m_i] == c)
        {
            ++m_i;
            return true;
        }
        return false;
    }
    bool peek(char c)
    {
        ws();
        return m_i < m_s.size() && m_s[m_i] == c;
    }
    bool atEnd()
    {
        ws();
        return m_i == m_s.size();
    }
    std::string string()
    {
        std::string out;
        if (!eat('"'))
            return fail(), out;
        while (m_i < m_s.size())
        {
            const char c = m_s[m_i++];
            if (c == '"')
                return out;
            if (c != '\\')
            {
                out += c;
                continue;
            }
            if (m_i >= m_s.size())
                break;
            const char e = m_s[m_i++];
            switch (e)
            {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': break;
            case 'b':
            case 'f': break;
            case 'u':
            {
                uint32_t cp = hex4();
                if (cp >= 0xD800 && cp < 0xDC00 && m_s.compare(m_i, 2, "\\u") == 0)
                {
                    m_i += 2;
                    const uint32_t lo = hex4();
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(out, cp);
                break;
            }
            default: out += e; break;
            }
        }
        return fail(), out;
    }
    // Any value; used for members that are not needed.
    void skip(int depth = 0)
    {
        ws();
        if (depth > 32 || m_i >= m_s.size())
            return fail();
        const char c = m_s[m_i];
        if (c == '"')
            string();
        else if (c == '{' || c == '[')
        {
            const char close = c == '{' ? '}' : ']';
            ++m_i;
            if (eat(close))
                return;
            do
            {
                if (close == '}')
                {
                    string();
                    if (!eat(':'))
                        return fail();
                }
                skip(depth + 1);
            } while (!failed && eat(','));
            if (!eat(close))
                fail();
        }
        else
        {
            const size_t start = m_i;
            while (m_i < m_s.size() && std::string_view(",}] \t\r\n").find(m_s[m_i]) == std::string_view::npos)
                ++m_i;
            if (m_i == start)
                fail();
        }
    }
    // A string value, or "" for null and other types.
    std::string optionalString()
    {
        if (peek('"'))
            return string();
        skip();
        return {};
    }
    unsigned long long number()
    {
        ws();
        const size_t start = m_i;
        skip();
        return failed ? 0u : std::strtoull(m_s.c_str() + start, nullptr, 10);
    }
    bool boolean()
    {
        ws();
        const bool v = m_s.compare(m_i, 4, "true") == 0;
        skip();
        return v;
    }

    void giveUp() { fail(); }

private:
    void fail()
    {
        failed = true;
        m_i = m_s.size();
    }
    uint32_t hex4()
    {
        if (m_i + 4 > m_s.size())
            return fail(), 0;
        const uint32_t v = static_cast<uint32_t>(std::strtoul(m_s.substr(m_i, 4).c_str(), nullptr, 16));
        m_i += 4;
        return v;
    }
    static void utf8(std::string &out, uint32_t cp)
    {
        if (cp < 0x80)
            out += static_cast<char>(cp);
        else if (cp < 0x800)
        {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 63));
        }
        else if (cp < 0x10000)
        {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 63));
            out += static_cast<char>(0x80 | (cp & 63));
        }
        else
        {
            out += static_cast<char>(0xF0 | ((cp >> 18) & 7));
            out += static_cast<char>(0x80 | ((cp >> 12) & 63));
            out += static_cast<char>(0x80 | ((cp >> 6) & 63));
            out += static_cast<char>(0x80 | (cp & 63));
        }
    }
    const std::string &m_s;
    size_t m_i = 0;
};

// The files of one release. Anything but a list of objects counts as none.
std::vector<ReleaseFile> readFiles(Json &j)
{
    std::vector<ReleaseFile> files;
    if (!j.peek('['))
        return j.skip(), files;
    j.eat('[');
    if (j.eat(']'))
        return files;
    do
    {
        if (!j.eat('{'))
            return j.giveUp(), files;
        ReleaseFile f;
        if (!j.eat('}'))
        {
            do
            {
                const std::string key = j.string();
                if (!j.eat(':'))
                    return j.giveUp(), files;
                if (key == "name")
                    f.name = j.optionalString();
                else if (key == "browser_download_url")
                    f.url = j.optionalString();
                else if (key == "size")
                    f.size = j.number();
                else if (key == "digest")
                {
                    const std::string d = j.optionalString();
                    f.sha256 = d.rfind("sha256:", 0) == 0 ? d.substr(7) : std::string();
                }
                else
                    j.skip();
            } while (!j.failed && j.eat(','));
            if (!j.eat('}'))
                return j.giveUp(), files;
        }
        files.push_back(std::move(f));
    } while (!j.failed && j.eat(','));
    if (!j.eat(']'))
        j.giveUp();
    return files;
}

// ---------------------------------------------------------------------------------------------
// HTTPS GET of the releases list. No cookies, no credentials, a generic User-Agent.
// ---------------------------------------------------------------------------------------------
struct Handle
{
    HINTERNET h = nullptr;
    ~Handle()
    {
        if (h)
            WinHttpCloseHandle(h);
    }
};
bool fetchReleases(std::string &body, std::string &error)
{
    constexpr size_t kMaxBody = 2u << 20;
    Handle session{WinHttpOpen(L"update-check", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0)};
    auto failed = [&](const char *what) {
        error = std::string(what) + " (error " + std::to_string(GetLastError()) + "). Check your internet connection.";
        return false;
    };
    if (!session.h)
        return failed("Could not start the request");
    WinHttpSetTimeouts(session.h, 10000, 10000, 10000, 15000);
    Handle connection{WinHttpConnect(session.h, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!connection.h)
        return failed("Could not connect to GitHub");
    Handle request{WinHttpOpenRequest(connection.h, L"GET", L"/repos/glhj2814/MarkOfKriRecomp/releases?per_page=30",
                                      nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    if (!request.h)
        return failed("Could not connect to GitHub");
    DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));
    if (!WinHttpSendRequest(request.h, L"Accept: application/vnd.github+json\r\n", static_cast<DWORD>(-1),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr))
        return failed("GitHub could not be reached");
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
    {
        error = status == 404 ? "The release list was not found on GitHub."
                : status == 403 || status == 429 ? "GitHub is limiting requests. Try again later."
                                                 : "GitHub answered with status " + std::to_string(status) + ".";
        return false;
    }
    body.clear();
    for (;;)
    {
        char buf[8192];
        DWORD n = 0;
        if (!WinHttpReadData(request.h, buf, sizeof(buf), &n))
            return failed("The answer from GitHub was cut off");
        if (n == 0)
            return true;
        body.append(buf, n);
        if (body.size() > kMaxBody)
        {
            error = "The answer from GitHub was too large.";
            return false;
        }
    }
}

// The release page may open with a header picture; the launcher shows the notes as plain text, so such lines are left out.
std::string withoutPictures(const std::string &notes)
{
    std::string out;
    for (size_t at = 0; at < notes.size();)
    {
        size_t end = notes.find('\n', at);
        end = end == std::string::npos ? notes.size() : end + 1;
        const bool blank = notes.find_first_not_of(" \t\r\n", at) >= end;
        if (notes.compare(at, 2, "![") != 0 && !(blank && out.empty()))
            out.append(notes, at, end - at);
        at = end;
    }
    return out;
}
} // namespace

std::string installedVersion(const fs::path &runnerExe)
{
    IniFile f;
    if (f.load(runnerExe.parent_path() / "version.txt") && !f.lines().empty())
    {
        std::string v = f.lines()[0];
        const size_t a = v.find_first_not_of(" \t"), b = v.find_last_not_of(" \t");
        v = a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
        if (isVersion(v))
            return v;
    }
    return kLauncherVersion;
}

bool isVersion(const std::string &v) { return parseVersion(v).ok; }

int compareVersions(const std::string &a, const std::string &b)
{
    const Version x = parseVersion(a), y = parseVersion(b);
    for (size_t i = 0; i < std::max(x.numbers.size(), y.numbers.size()); ++i)
    {
        const int c = compareNumbers(i < x.numbers.size() ? x.numbers[i] : "0", i < y.numbers.size() ? y.numbers[i] : "0");
        if (c)
            return c < 0 ? -1 : 1;
    }
    // A pre-release comes before its release.
    if (x.pre.empty() != y.pre.empty())
        return x.pre.empty() ? 1 : -1;
    for (size_t i = 0; i < std::min(x.pre.size(), y.pre.size()); ++i)
    {
        const bool nx = allDigits(x.pre[i]), ny = allDigits(y.pre[i]);
        const int c = nx && ny ? compareNumbers(x.pre[i], y.pre[i]) : nx != ny ? (nx ? -1 : 1) : x.pre[i].compare(y.pre[i]);
        if (c)
            return c < 0 ? -1 : 1;
    }
    return x.pre.size() == y.pre.size() ? 0 : x.pre.size() < y.pre.size() ? -1 : 1;
}

bool parseReleases(const std::string &json, std::vector<Release> &out, std::string &error)
{
    out.clear();
    Json j(json);
    bool ok = j.eat('[');
    if (ok && !j.eat(']'))
    {
        do
        {
            Release r;
            if (!j.eat('{'))
            {
                ok = false;
                break;
            }
            if (!j.eat('}'))
            {
                do
                {
                    const std::string key = j.string();
                    if (!j.eat(':'))
                    {
                        ok = false;
                        break;
                    }
                    if (key == "tag_name")
                        r.tag = j.optionalString();
                    else if (key == "name")
                        r.name = j.optionalString();
                    else if (key == "body")
                        r.notes = withoutPictures(j.optionalString());
                    else if (key == "html_url")
                        r.url = j.optionalString();
                    else if (key == "assets")
                        r.files = readFiles(j);
                    else if (key == "draft")
                        r.draft = j.boolean();
                    else if (key == "prerelease")
                        r.prerelease = j.boolean();
                    else
                        j.skip();
                } while (ok && !j.failed && j.eat(','));
                ok = ok && j.eat('}');
            }
            out.push_back(std::move(r));
        } while (ok && !j.failed && j.eat(','));
        ok = ok && j.eat(']');
    }
    if (!ok || j.failed || !j.atEnd())
    {
        out.clear();
        error = "The release list could not be understood.";
        return false;
    }
    return true;
}

const Release *newestRelease(const std::vector<Release> &releases)
{
    const Release *best = nullptr;
    for (const Release &r : releases)
        if (!r.draft && isVersion(r.tag) && (!best || compareVersions(r.tag, best->tag) > 0))
            best = &r;
    return best;
}

bool isProjectUrl(const std::string &url)
{
    static const std::string prefix = "https://github.com/glhj2814/MarkOfKriRecomp/";
    return url.rfind(prefix, 0) == 0 && url.find("..") == std::string::npos &&
           std::all_of(url.begin(), url.end(), [](unsigned char c) { return c > ' ' && c < 127 && c != '"'; });
}

UpdateResult evaluateReleases(const std::string &json, const std::string &installed)
{
    UpdateResult u;
    std::vector<Release> list;
    if (!parseReleases(json, list, u.error))
        return u;
    u.ok = true;
    if (const Release *r = newestRelease(list))
    {
        u.release = *r;
        u.available = compareVersions(r->tag, installed) > 0;
        if (!isProjectUrl(u.release.url))
            u.release.url = kReleasesPage;
    }
    else
        u.none = true;
    return u;
}

void UpdateJob::start(const std::string &installed)
{
    if (active() && !done())
        return;
    m_state = std::make_shared<State>();
    std::thread([s = m_state, installed] {
        try
        {
            std::string body, error;
            if (fetchReleases(body, error))
                s->result = evaluateReleases(body, installed);
            else
                s->result.error = error;
        }
        catch (const std::exception &e)
        {
            s->result = {};
            s->result.error = std::string("The update check failed: ") + e.what();
        }
        s->done = true;
    }).detach();
}

UpdateResult UpdateJob::take()
{
    UpdateResult r = m_state ? m_state->result : UpdateResult{};
    m_state.reset();
    return r;
}
} // namespace mokl
