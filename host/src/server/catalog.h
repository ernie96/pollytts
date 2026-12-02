// Voice catalog: reads the voice metadata shipped in the bundle folder.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace pollyhost {

enum class Engine { Neural, Ivona };

struct Voice {
    std::string id;           // en_us_salli24_a11y, eng.usa.nina
    Engine engine = Engine::Neural;
    std::string language;     // BCP 47, e.g. en-US
    std::string gender;       // Female / Male
    int sample_rate = 0;
    std::string name;         // Salli, Nina
    std::filesystem::path root;  // bundle folder the voice's files are in
};

// bundle_root holds madeleine_ntts/ and kindle_ivona_android/ (either may be missing).
std::vector<Voice> load_catalog(const std::filesystem::path& bundle_root, std::string& warnings);

// Minimal JSON helpers for the flat metadata files (exposed for tests).
std::string json_string(const std::string& json, const std::string& key);
int json_int(const std::string& json, const std::string& key, int fallback);
std::vector<std::string> json_objects_in_array(const std::string& json, const std::string& array_key);

}  // namespace pollyhost
