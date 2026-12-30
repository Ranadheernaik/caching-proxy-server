#include "http.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace http {
namespace {

constexpr int kDefaultTtlSeconds = 60;  // when the origin doesn't say how long
constexpr int kMaxTtlSeconds = 86400;

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string::npos) return "";
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

bool all_digits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

const std::string* find(const Headers& headers, const std::string& name) {
    for (const auto& [key, value] : headers)
        if (lower(key) == name) return &value;
    return nullptr;
}

// Reads "Name: value" lines, starting after the first line. Returns false if one is malformed.
bool parse_headers(const std::string& head, Headers& out) {
    std::size_t pos = head.find("\r\n");
    if (pos == std::string::npos) return false;
    pos += 2;
    for (;;) {
        const std::size_t end = head.find("\r\n", pos);
        if (end == std::string::npos) return false;
        if (end == pos) return true;
        const std::string line = head.substr(pos, end - pos);
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) return false;
        const std::string name = line.substr(0, colon);
        if (name.find_first_of(" \t") != std::string::npos) return false;
        if (line.find_first_of("\r\n") != std::string::npos) return false;
        out.emplace_back(name, trim(line.substr(colon + 1)));
        pos = end + 2;
    }
}

bool split_host_port(const std::string& authority, const std::string& default_port, Request& r) {
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    std::size_t colon;
    if (authority[0] == '[') {  // IPv6, such as [::1]:8080
        const std::size_t close = authority.find(']');
        if (close == std::string::npos) return false;
        r.host = authority.substr(1, close - 1);
        if (close + 1 == authority.size()) {
            r.port = default_port;
            return !r.host.empty();
        }
        colon = close + 1;
        if (authority[colon] != ':') return false;
    } else {
        colon = authority.find(':');
        r.host = authority.substr(0, colon);
    }
    r.port = colon == std::string::npos ? default_port : authority.substr(colon + 1);
    return !r.host.empty() && all_digits(r.port) && r.port.size() <= 5 && std::stoi(r.port) >= 1 &&
           std::stoi(r.port) <= 65535;
}

// Value of a Cache-Control directive such as max-age, or -1.
long directive_seconds(const std::string& cache_control, const std::string& name) {
    std::stringstream parts(cache_control);
    std::string part;
    while (std::getline(parts, part, ',')) {
        part = trim(part);
        if (part.rfind(name + "=", 0) != 0) continue;
        const std::string value = part.substr(name.size() + 1);
        if (!all_digits(value)) return 0;
        return value.size() > 9 ? kMaxTtlSeconds : std::min<long>(std::stol(value), kMaxTtlSeconds);
    }
    return -1;
}

}  // namespace

ParseResult parse_request(const std::string& head) {
    Request r;
    std::istringstream line(head.substr(0, head.find("\r\n")));
    std::string target, version, extra;
    if (!(line >> r.method >> target >> version) || (line >> extra)) return {std::nullopt, 400};
    if (version != "HTTP/1.1" && version != "HTTP/1.0") return {std::nullopt, 505};
    if (!parse_headers(head, r.headers)) return {std::nullopt, 400};

    if (r.method == "CONNECT") {
        if (!split_host_port(target, "443", r)) return {std::nullopt, 400};
        return {r, 0};
    }

    if (lower(target.substr(0, 7)) != "http://") return {std::nullopt, 400};
    const std::size_t slash = target.find_first_of("/?", 7);
    if (!split_host_port(target.substr(7, slash == std::string::npos ? std::string::npos : slash - 7), "80", r))
        return {std::nullopt, 400};
    r.path = slash == std::string::npos ? "/" : target.substr(slash);
    if (r.path[0] == '?') r.path.insert(0, "/");

    // Two servers disagreeing about where a request ends is how request smuggling works,
    // so anything ambiguous is refused.
    if (find(r.headers, "transfer-encoding")) return {std::nullopt, 501};
    int lengths = 0;
    for (const auto& [key, value] : r.headers) {
        if (lower(key) != "content-length") continue;
        if (++lengths > 1 || !all_digits(value) || value.size() > 12) return {std::nullopt, 400};
        r.content_length = std::stoull(value);
    }
    return {r, 0};
}

std::string to_origin(const Request& r) {
    std::vector<std::string> drop = {"host",       "connection",          "proxy-connection",   "keep-alive", "te",
                                     "trailer",    "upgrade",             "proxy-authorization"};
    if (const auto* connection = find(r.headers, "connection")) {  // it can name more headers to drop
        std::stringstream names(*connection);
        std::string name;
        while (std::getline(names, name, ',')) drop.push_back(lower(trim(name)));
    }
    std::string host = r.host.find(':') != std::string::npos ? "[" + r.host + "]" : r.host;
    if (r.port != "80") host += ":" + r.port;

    std::string out = r.method + " " + r.path + " HTTP/1.1\r\nHost: " + host + "\r\n";
    for (const auto& [key, value] : r.headers)
        if (lower(key) == "content-length" || std::find(drop.begin(), drop.end(), lower(key)) == drop.end())
            out += key + ": " + value + "\r\n";
    return out + "Connection: close\r\n\r\n";  // the origin closing the connection marks the end
}

std::string cache_key(const Request& r) { return lower(r.host) + ":" + r.port + r.path; }

bool request_allows_cache(const Request& r) {
    if (r.method != "GET" || r.content_length > 0) return false;
    // These make a response personal or partial, so it must not be shared.
    for (const char* name : {"authorization", "cookie", "range"})
        if (find(r.headers, name)) return false;
    for (const auto& [key, value] : r.headers)
        if (lower(key).rfind("if-", 0) == 0) return false;
    const auto* control = find(r.headers, "cache-control");
    return !control || (lower(*control).find("no-store") == std::string::npos &&
                        lower(*control).find("no-cache") == std::string::npos);
}

std::chrono::seconds cache_ttl(const std::string& response) {
    using std::chrono::seconds;
    if (response.compare(0, 7, "HTTP/1.") != 0 || response.compare(8, 5, " 200 ") != 0) return seconds(0);
    Headers headers;
    if (!parse_headers(response, headers)) return seconds(0);
    if (find(headers, "set-cookie") || find(headers, "vary")) return seconds(0);

    std::string control;
    for (const auto& [key, value] : headers)
        if (lower(key) == "cache-control") control += lower(value) + ",";
    for (const char* word : {"no-store", "no-cache", "private"})
        if (control.find(word) != std::string::npos) return seconds(0);
    if (const long s = directive_seconds(control, "s-maxage"); s >= 0) return seconds(s);
    if (const long s = directive_seconds(control, "max-age"); s >= 0) return seconds(s);
    // Expires is not parsed, so a response that relies on it is not stored.
    if (find(headers, "expires")) return seconds(0);
    return seconds(kDefaultTtlSeconds);
}

bool is_complete(const std::string& response) {
    const std::size_t end = response.find("\r\n\r\n");
    Headers headers;
    if (end == std::string::npos || !parse_headers(response, headers)) return false;
    const std::size_t body = response.size() - end - 4;
    if (find(headers, "transfer-encoding"))
        return body >= 5 && response.compare(response.size() - 5, 5, "0\r\n\r\n") == 0;
    const auto* length = find(headers, "content-length");
    return length && all_digits(*length) && length->size() <= 12 && std::stoull(*length) == body;
}

std::string error_response(int status) {
    const char* reason = "Error";
    switch (status) {
        case 400: reason = "Bad Request"; break;
        case 403: reason = "Forbidden"; break;
        case 408: reason = "Request Timeout"; break;
        case 431: reason = "Request Header Fields Too Large"; break;
        case 501: reason = "Not Implemented"; break;
        case 502: reason = "Bad Gateway"; break;
        case 503: reason = "Service Unavailable"; break;
        case 504: reason = "Gateway Timeout"; break;
        case 505: reason = "HTTP Version Not Supported"; break;
    }
    const std::string body = std::to_string(status) + " " + reason + "\n";
    return "HTTP/1.1 " + std::to_string(status) + " " + reason +
           "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n\r\n" + body;
}

}  // namespace http
