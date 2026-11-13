// Minimal ordered JSON value with parser and pretty writer (no dependencies).
#pragma once
#include <string>
#include <vector>
#include <memory>
#include <utility>

namespace ve {

class Json {
public:
    enum Type { Null, Bool, Number, String, Array, Object };
    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : t_(Bool), b_(b) {}
    Json(int v) : t_(Number), n_(v) {}
    Json(double v) : t_(Number), n_(v) {}
    Json(const char* s) : t_(String), s_(s) {}
    Json(std::string s) : t_(String), s_(std::move(s)) {}
    static Json array() { Json j; j.t_ = Array; return j; }
    static Json object() { Json j; j.t_ = Object; return j; }

    Type type() const { return t_; }
    bool isNull() const { return t_ == Null; }
    bool isNum() const { return t_ == Number; }
    bool isStr() const { return t_ == String; }
    bool isArr() const { return t_ == Array; }
    bool isObj() const { return t_ == Object; }
    bool isBool() const { return t_ == Bool; }

    double num(double def = 0) const { return t_ == Number ? n_ : (t_ == Bool ? (b_ ? 1 : 0) : def); }
    bool boolean(bool def = false) const { return t_ == Bool ? b_ : (t_ == Number ? n_ != 0 : def); }
    const std::string& str() const { static std::string e; return t_ == String ? s_ : e; }
    std::string str(const std::string& def) const { return t_ == String ? s_ : def; }

    // array
    size_t size() const { return t_ == Array ? arr_.size() : (t_ == Object ? obj_.size() : 0); }
    const Json& operator[](size_t i) const { static Json n; return (t_ == Array && i < arr_.size()) ? arr_[i] : n; }
    Json& at(size_t i) { return arr_[i]; }
    void push(Json v) { if (t_ != Array) { *this = array(); } arr_.push_back(std::move(v)); }
    std::vector<Json>& items() { return arr_; }
    const std::vector<Json>& items() const { return arr_; }

    // object
    const Json& operator[](const std::string& k) const;
    Json& operator[](const std::string& k);  // inserts
    bool has(const std::string& k) const;
    void erase(const std::string& k);
    std::vector<std::pair<std::string, Json>>& members() { return obj_; }
    const std::vector<std::pair<std::string, Json>>& members() const { return obj_; }

    double get(const std::string& k, double def) const { const Json& j = (*this)[k]; return j.isNum() ? j.n_ : def; }
    std::string get(const std::string& k, const char* def) const { const Json& j = (*this)[k]; return j.isStr() ? j.s_ : def; }
    bool getBool(const std::string& k, bool def) const { const Json& j = (*this)[k]; return j.isNull() ? def : j.boolean(def); }

    static bool parse(const std::string& text, Json& out, std::string* err = nullptr);
    std::string dump(int indent = 2) const;

private:
    void dumpTo(std::string& o, int indent, int depth) const;
    Type t_ = Null;
    bool b_ = false;
    double n_ = 0;
    std::string s_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;
};

}  // namespace ve
