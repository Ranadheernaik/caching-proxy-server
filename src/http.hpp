#pragma once
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace http {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct Request {
    std::string method, host, port, path;
    Headers headers;
    std::size_t content_length = 0;
};

struct ParseResult {
    std::optional<Request> request;
    int error = 0;  // HTTP status to send back when request is empty
};

// `head` is everything up to and including the blank line.
ParseResult parse_request(const std::string& head);

// The request as sent to the origin: path only, and without headers meant for the proxy.
std::string to_origin(const Request& request);

std::string cache_key(const Request& request);
bool request_allows_cache(const Request& request);

// How long a complete response may be stored. Zero means "do not store".
std::chrono::seconds cache_ttl(const std::string& response);

// False when the connection was cut before the whole body arrived.
bool is_complete(const std::string& response);

std::string error_response(int status);

}  // namespace http
