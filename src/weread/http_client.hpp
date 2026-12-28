#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace wr {

struct HttpResponse {
    long status_code = 0;
    std::string body;
    std::string error;
    bool ok() const { return error.empty() && status_code >= 200 && status_code < 300; }
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    bool load_cookies(const std::string& path);
    bool save_cookies(const std::string& path) const;
    void set_cookie(const std::string& name, const std::string& value);
    void import_cookie_header(const std::string& cookie_header);
    std::string get_cookie(const std::string& name) const;
    void clear_cookies();

    HttpResponse get(const std::string& url, const std::map<std::string, std::string>& extra_headers = {});
    HttpResponse post_json(const std::string& url, const std::string& json_body,
                           const std::map<std::string, std::string>& extra_headers = {});

    // Fast (<0.1ms) check via /proc/net/route on Kindle to detect airplane mode / Wi-Fi off
    // so offline book opening never stalls waiting on curl DNS/TCP timeouts.
    static bool has_network_route();

    // Stream large file directly to disk with low RAM usage; progress_cb returns false to abort.
    using ProgressCb = std::function<bool(int64_t dl_now, int64_t dl_total)>;
    bool download_file(const std::string& url, const std::string& dest_path,
                       const ProgressCb& progress_cb = nullptr, std::string* err = nullptr,
                       const std::map<std::string, std::string>& extra_headers = {});

private:
    HttpResponse request(const std::string& method, const std::string& url,
                         const std::string& body, const std::map<std::string, std::string>& extra_headers);
    std::string build_cookie_header() const;
    void parse_set_cookie(const std::string& header_line);

    mutable std::mutex cookie_mu_;
    std::map<std::string, std::string> cookies_;
};

} // namespace wr
