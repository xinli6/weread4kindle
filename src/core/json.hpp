#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wr {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    using Array  = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() : type_(Type::Null) {}
    Json(std::nullptr_t) : type_(Type::Null) {}
    Json(bool b) : type_(Type::Bool), bool_val_(b) {}
    Json(int v) : type_(Type::Number), num_val_(static_cast<double>(v)) {}
    Json(int64_t v) : type_(Type::Number), num_val_(static_cast<double>(v)) {}
    Json(double v) : type_(Type::Number), num_val_(v) {}
    Json(const char* s) : type_(Type::String), str_val_(s ? s : "") {}
    Json(std::string s) : type_(Type::String), str_val_(std::move(s)) {}
    Json(Array a) : type_(Type::Array), arr_val_(std::move(a)) {}
    Json(Object o) : type_(Type::Object), obj_val_(std::move(o)) {}

    static Json array()  { return Json(Array{}); }
    static Json object() { return Json(Object{}); }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool def = false) const { return is_bool() ? bool_val_ : def; }
    double as_double(double def = 0.0) const { return is_number() ? num_val_ : def; }
    int64_t as_int64(int64_t def = 0) const { return is_number() ? static_cast<int64_t>(num_val_) : def; }
    int as_int(int def = 0) const { return is_number() ? static_cast<int>(num_val_) : def; }
    const std::string& as_string() const {
        static const std::string empty;
        return is_string() ? str_val_ : empty;
    }
    std::string as_string(const std::string& def) const { return is_string() ? str_val_ : def; }

    const Array& as_array() const {
        static const Array empty;
        return is_array() ? arr_val_ : empty;
    }
    Array& as_array_mut() {
        if (!is_array()) { type_ = Type::Array; arr_val_.clear(); }
        return arr_val_;
    }

    const Object& as_object() const {
        static const Object empty;
        return is_object() ? obj_val_ : empty;
    }
    Object& as_object_mut() {
        if (!is_object()) { type_ = Type::Object; obj_val_.clear(); }
        return obj_val_;
    }

    bool contains(const std::string& key) const {
        return is_object() && obj_val_.find(key) != obj_val_.end();
    }

    const Json& operator[](const std::string& key) const {
        static const Json null_val;
        if (!is_object()) return null_val;
        auto it = obj_val_.find(key);
        return it != obj_val_.end() ? it->second : null_val;
    }

    Json& operator[](const std::string& key) {
        if (!is_object()) { type_ = Type::Object; obj_val_.clear(); }
        return obj_val_[key];
    }

    void push_back(Json v) {
        if (!is_array()) { type_ = Type::Array; arr_val_.clear(); }
        arr_val_.push_back(std::move(v));
    }

    size_t size() const {
        if (is_array()) return arr_val_.size();
        if (is_object()) return obj_val_.size();
        return 0;
    }

    std::string dump(int indent = -1) const;
    static bool parse(const std::string& text, Json& out, std::string* err = nullptr);

private:
    Type type_ = Type::Null;
    bool bool_val_ = false;
    double num_val_ = 0.0;
    std::string str_val_;
    Array arr_val_;
    Object obj_val_;
};

} // namespace wr
