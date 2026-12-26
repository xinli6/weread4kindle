#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wr {

// Standard cryptographic hashes (lowercase hex output)
std::string md5_hex(const std::string& data);
std::string sha256_hex(const std::string& data);

// Base64 encode/decode helpers
std::string base64_encode(const std::string& in);
std::string base64_decode(const std::string& in);

// Percent-encode (RFC 3986, space -> %20) and sorted query builder
std::string weread_percent_encode(const std::string& s);
std::string weread_sorted_query(const std::map<std::string, std::string>& params);

// WeRead web ID obfuscation used for bookId (b), chapterUid (c), and timestamp (pc)
std::string weread_hash_id(const std::string& id);

// WeRead 0x15051505 request signature (s) used by /web/book/chapter/*
std::string weread_cal_hash(const std::string& query);

// WeRead User-Agent -> web appId derivation (wb...h...)
std::string weread_web_app_id(const std::string& user_agent);

// Compute WeRead /web/book/read SHA-256 request signature (sg)
std::string weread_sign_params(const std::map<std::string, std::string>& params);

// Decode WeRead web chapter parts (e_0 + e_1 + e_3 or t_0 + t_1):
// MD5 check -> strip 32-char prefix -> drop lead char -> reverseSwaps -> Base64 decode
std::string decode_weread_chapter(const std::vector<std::string>& parts);

} // namespace wr
