// DSAsset/ExactJson.cpp - see ExactJson.h
#include "DSAsset/ExactJson.h"
#include <cctype>
#include <set>

namespace DSAsset {

    namespace {
        class Parser {
            const std::string& _s;
            size_t _p = 0;
            size_t _maxDepth;

            [[noreturn]] void fail(const std::string& why) { throw ExactJsonError(why + " at offset " + std::to_string(_p)); }

            void ws() {
                while ((_p < _s.size()) && ((_s[_p] == ' ') || (_s[_p] == '\t') || (_s[_p] == '\n') || (_s[_p] == '\r'))) _p++;
            }

            char peek() {
                if (_p >= _s.size()) fail("unexpected end");
                return _s[_p];
            }

            void expect(const char* lit) {
                for (const char* c = lit; *c; c++) {
                    if ((_p >= _s.size()) || (_s[_p] != *c)) fail(std::string("expected ") + lit);
                    _p++;
                }
            }

            std::string str() {
                if (peek() != '"') fail("expected string");
                _p++;
                std::string out;
                while (true) {
                    if (_p >= _s.size()) fail("unterminated string");
                    char c = _s[_p++];
                    if (c == '"') return out;
                    if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
                    if (c != '\\') {
                        out.push_back(c);
                        continue;
                    }
                    if (_p >= _s.size()) fail("unterminated escape");
                    char e = _s[_p++];
                    switch (e) {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u': {
                            //kept verbatim: only keys, scripts and amounts are ever compared
                            if (_p + 4 > _s.size()) fail("short \\u escape");
                            for (size_t i = 0; i < 4; i++) {
                                if (!isxdigit(static_cast<unsigned char>(_s[_p + i]))) fail("bad \\u escape");
                            }
                            out += "\\u" + _s.substr(_p, 4);
                            _p += 4;
                            break;
                        }
                        default: fail("bad escape");
                    }
                }
            }

            std::string number() {
                size_t start = _p;
                if (peek() == '-') _p++;
                if (_p >= _s.size() || !isdigit(static_cast<unsigned char>(_s[_p]))) fail("bad number");
                if (_s[_p] == '0') {
                    _p++;
                } else {
                    while ((_p < _s.size()) && isdigit(static_cast<unsigned char>(_s[_p]))) _p++;
                }
                if ((_p < _s.size()) && (_s[_p] == '.')) {
                    _p++;
                    if (_p >= _s.size() || !isdigit(static_cast<unsigned char>(_s[_p]))) fail("bad fraction");
                    while ((_p < _s.size()) && isdigit(static_cast<unsigned char>(_s[_p]))) _p++;
                }
                if ((_p < _s.size()) && ((_s[_p] == 'e') || (_s[_p] == 'E'))) {
                    _p++;
                    if ((_p < _s.size()) && ((_s[_p] == '+') || (_s[_p] == '-'))) _p++;
                    if (_p >= _s.size() || !isdigit(static_cast<unsigned char>(_s[_p]))) fail("bad exponent");
                    while ((_p < _s.size()) && isdigit(static_cast<unsigned char>(_s[_p]))) _p++;
                }
                return _s.substr(start, _p - start);
            }

            ExactJson value(size_t depth) {
                if (depth > _maxDepth) fail("nesting too deep");
                ws();
                ExactJson v;
                char c = peek();
                if (c == '{') {
                    _p++;
                    v.kind = ExactJson::Kind::Object;
                    std::set<std::string> keys;
                    ws();
                    if (peek() == '}') {
                        _p++;
                        return v;
                    }
                    while (true) {
                        ws();
                        std::string k = str();
                        if (!keys.insert(k).second) fail("duplicate key " + k);
                        ws();
                        expect(":");
                        v.members.emplace_back(k, value(depth + 1));
                        ws();
                        if (peek() == ',') {
                            _p++;
                            continue;
                        }
                        expect("}");
                        return v;
                    }
                }
                if (c == '[') {
                    _p++;
                    v.kind = ExactJson::Kind::Array;
                    ws();
                    if (peek() == ']') {
                        _p++;
                        return v;
                    }
                    while (true) {
                        v.items.push_back(value(depth + 1));
                        ws();
                        if (peek() == ',') {
                            _p++;
                            continue;
                        }
                        expect("]");
                        return v;
                    }
                }
                if (c == '"') {
                    v.kind = ExactJson::Kind::String;
                    v.text = str();
                    return v;
                }
                if (c == 't') {
                    expect("true");
                    v.kind = ExactJson::Kind::Bool;
                    v.boolean = true;
                    return v;
                }
                if (c == 'f') {
                    expect("false");
                    v.kind = ExactJson::Kind::Bool;
                    return v;
                }
                if (c == 'n') {
                    expect("null");
                    return v;
                }
                v.kind = ExactJson::Kind::Number;
                v.text = number();
                return v;
            }

        public:
            Parser(const std::string& s, size_t maxDepth) : _s(s), _maxDepth(maxDepth) {}

            ExactJson parse() {
                ExactJson v = value(0);
                ws();
                if (_p != _s.size()) fail("trailing data");
                return v;
            }
        };
    } // namespace

    const ExactJson* ExactJson::get(const std::string& key) const {
        if (kind != Kind::Object) return nullptr;
        for (const auto& m: members) {
            if (m.first == key) return &m.second;
        }
        return nullptr;
    }

    const ExactJson* ExactJson::at(size_t i) const {
        if ((kind != Kind::Array) || (i >= items.size())) return nullptr;
        return &items[i];
    }

    ExactJson parseExactJson(const std::string& text, size_t maxDepth) {
        return Parser(text, maxDepth).parse();
    }

} // namespace DSAsset
