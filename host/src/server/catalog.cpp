#include "catalog.h"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace pollyhost {

namespace fs = std::filesystem;

namespace {

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

size_t skip_ws(const std::string& s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
    return i;
}

// Position just after `"key"` followed by optional whitespace and ':'; npos if absent.
size_t find_value(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        size_t i = skip_ws(json, pos + needle.size());
        if (i < json.size() && json[i] == ':') return skip_ws(json, i + 1);
        pos += needle.size();
    }
    return std::string::npos;
}

std::string parse_string_at(const std::string& s, size_t i) {
    if (i >= s.size() || s[i] != '"') return {};
    std::string out;
    for (++i; i < s.size() && s[i] != '"'; ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) ++i;  // metadata strings have no escapes we need to decode
        out.push_back(s[i]);
    }
    return out;
}

// Index just past the bracketed value starting at i ('{' or '['), honouring strings.
size_t match_bracket(const std::string& s, size_t i) {
    int depth = 0;
    bool in_str = false;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
            if (c == '\\') ++i;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{' || c == '[') ++depth;
        else if ((c == '}' || c == ']') && --depth == 0) return i + 1;
    }
    return s.size();
}

}  // namespace

std::string json_string(const std::string& json, const std::string& key) {
    size_t i = find_value(json, key);
    return i == std::string::npos ? std::string() : parse_string_at(json, i);
}

int json_int(const std::string& json, const std::string& key, int fallback) {
    size_t i = find_value(json, key);
    if (i == std::string::npos) return fallback;
    try {
        return std::stoi(json.substr(i, 16));
    } catch (...) {
        return fallback;
    }
}

std::vector<std::string> json_objects_in_array(const std::string& json, const std::string& array_key) {
    std::vector<std::string> out;
    size_t i = find_value(json, array_key);
    if (i == std::string::npos || json[i] != '[') return out;
    size_t end = match_bracket(json, i);
    for (size_t p = i + 1; p < end; ++p) {
        if (json[p] == '{') {
            size_t q = match_bracket(json, p);
            out.push_back(json.substr(p, q - p));
            p = q - 1;
        }
    }
    return out;
}

std::vector<Voice> load_catalog(const fs::path& root, std::string& warnings) {
    std::vector<Voice> voices;
    std::error_code ec;

    const fs::path neural = root / "madeleine_ntts" / "ivonatts";
    if (fs::is_directory(neural, ec)) {
        for (const auto& e : fs::directory_iterator(neural, ec)) {
            const std::string file = e.path().filename().string();
            if (file.size() < 10 || file.substr(file.size() - 10) != "_a11y.json") continue;
            std::string j = read_file(e.path());
            Voice v;
            v.id = file.substr(0, file.size() - 5);
            v.engine = Engine::Neural;
            v.root = root;
            v.name = json_string(j, "visible_name");
            v.gender = json_string(j, "gender");
            v.sample_rate = json_int(j, "sample_rate", 24000);
            size_t lc = find_value(j, "language_codes");
            if (lc != std::string::npos && j[lc] == '[') v.language = parse_string_at(j, skip_ws(j, lc + 1));
            if (v.name.empty()) v.name = v.id;
            voices.push_back(v);
        }
    }

    const fs::path kindle = root / "kindle_ivona_android";
    const fs::path catalog = kindle / "contentsupport.json";
    if (fs::exists(catalog, ec)) {
        std::string j = read_file(catalog);
        for (const std::string& pack : json_objects_in_array(j, "supportPacks")) {
            std::string loc = json_string(pack, "install_location");
            while (!loc.empty() && (loc.back() == '/' || loc.back() == '\\')) loc.pop_back();
            std::string id = loc.substr(loc.find_last_of("/\\") + 1);
            fs::path dir = kindle / "voices" / "tts" / "ivona" / id;
            if (id.empty() || !fs::is_directory(dir, ec)) continue;
            Voice v;
            v.id = id;
            v.engine = Engine::Ivona;
            v.root = root;
            v.name = json_string(pack, "display_name");
            v.language = json_string(pack, "language");
            std::replace(v.language.begin(), v.language.end(), '_', '-');
            v.sample_rate = 22050;
            v.gender = "Female";
            for (const auto& f : fs::directory_iterator(dir, ec)) {
                if (f.path().extension() != ".json") continue;
                std::string g = json_string(read_file(f.path()), "gender");
                if (!g.empty()) {
                    v.gender = g;
                    break;
                }
            }
            if (v.name.empty()) v.name = id;
            voices.push_back(v);
        }
    }
    if (voices.empty()) warnings += "no voices found under " + root.string() + "\n";
    std::sort(voices.begin(), voices.end(), [](const Voice& a, const Voice& b) {
        return a.language != b.language ? a.language < b.language : a.name < b.name;
    });
    return voices;
}

}  // namespace pollyhost
