/*
 * Copyright (C) 2026 BlissLabs
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "hwdb_sensor.h"
#include <algorithm>
#include <cctype>
#include <fnmatch.h>
#include <fstream>
#include <map>
#include <new>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

struct HwdbEntry {
    std::vector<std::string> matches;
    std::map<std::string, std::string> properties;
};

struct hwdb_sensor_context {
    std::vector<HwdbEntry> entries;
};

// Helper to trim whitespace from the end of a string
static inline void rtrim(std::string& s) {
    s.erase(std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base(), s.end());
}

// Helper to trim leading and trailing whitespace from a string
static inline void trim(std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    if (start > 0) {
        s.erase(0, start);
    }
    rtrim(s);
}

// Strip trailing inline comment on a match line (a '#' preceded by whitespace).
// Requiring preceding whitespace preserves literal '#' characters that can
// legitimately appear in DMI strings (e.g. HP SKUs like "skuX8X61UC#ABA").
static inline void strip_match_trailing_comment(std::string& line) {
    for (size_t i = 1; i < line.size(); ++i) {
        if (line[i] == '#' && (line[i - 1] == ' ' || line[i - 1] == '\t')) {
            line.resize(i);
            break;
        }
    }
}

static inline void flush_entry(hwdb_sensor_context* ctx, HwdbEntry& entry, bool& collecting_properties) {
    if (!entry.matches.empty() && !entry.properties.empty()) {
        ctx->entries.push_back(std::move(entry));
    }
    entry.matches.clear();
    entry.properties.clear();
    collecting_properties = false;
}

static bool parse_hwdb_file(hwdb_sensor_context* ctx, const char* path) {
    if (!path || path[0] == '\0') {
        return false;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }

    std::ifstream file(path);
    if (!file.is_open()) {
        return false;
    }

    std::string line;
    HwdbEntry current_entry;
    bool collecting_properties = false;

    while (std::getline(file, line)) {
        // Strip trailing CR/LF/whitespace first for empty/comment detection,
        // while preserving leading indentation to distinguish match vs property lines.
        rtrim(line);

        // Blank lines terminate the current hwdb record (and discard any orphan matches).
        if (line.empty()) {
            flush_entry(ctx, current_entry, collecting_properties);
            continue;
        }

        // Full-line comments (first non-whitespace character is '#') are skipped
        // without terminating the current record, as 60-sensor.hwdb places
        // descriptive comments between consecutive match patterns of the same record.
        size_t first_non_ws = line.find_first_not_of(" \t");
        if (first_non_ws == std::string::npos) {
            flush_entry(ctx, current_entry, collecting_properties);
            continue;
        }
        if (line[first_non_ws] == '#') {
            continue;
        }

        if (line[0] == ' ' || line[0] == '\t') {
            // Property line: ignore if no match patterns precede it
            if (current_entry.matches.empty()) {
                continue;
            }
            size_t eq_pos = line.find('=');
            if (eq_pos != std::string::npos) {
                std::string key = line.substr(0, eq_pos);
                std::string value = line.substr(eq_pos + 1);

                trim(key);
                trim(value);

                if (!key.empty()) {
                    current_entry.properties[key] = value;
                    collecting_properties = true;
                }
            }
        } else {
            // Match pattern line
            if (collecting_properties) {
                flush_entry(ctx, current_entry, collecting_properties);
            }

            strip_match_trailing_comment(line);
            rtrim(line);

            if (!line.empty()) {
                current_entry.matches.push_back(line);
            }
        }
    }

    // Push the last entry
    flush_entry(ctx, current_entry, collecting_properties);

    return true;
}

hwdb_sensor_context* hwdb_sensor_init(const char* custom_path) {
    hwdb_sensor_context* ctx = new (std::nothrow) hwdb_sensor_context();
    if (!ctx) {
        return nullptr;
    }

    if (custom_path != nullptr) {
        if (parse_hwdb_file(ctx, custom_path)) {
            return ctx;
        }
    } else {
        // Try Android property first if on Android
#ifdef __ANDROID__
        char prop_value[PROP_VALUE_MAX];
        if (__system_property_get("persist.vendor.sensor.hwdb_path", prop_value) > 0) {
            if (parse_hwdb_file(ctx, prop_value)) {
                return ctx;
            }
        }

        // Fallback Android path if property isn't set or failed to load
        if (parse_hwdb_file(ctx, "/vendor/etc/60-sensor.hwdb")) {
            return ctx;
        }
#endif
        // Try default Linux locations
        const char* default_paths[] = {
            "/etc/udev/hwdb.d/60-sensor.hwdb",
            "/usr/lib/udev/hwdb.d/60-sensor.hwdb"
        };
        for (const char* path : default_paths) {
            if (parse_hwdb_file(ctx, path)) {
                return ctx;
            }
        }
    }

    // Failed to find or parse any hwdb file
    delete ctx;
    return nullptr;
}

void hwdb_sensor_free(hwdb_sensor_context* ctx) {
    delete ctx;
}

const char* hwdb_sensor_get_property(const hwdb_sensor_context* ctx, const char* modalias, const char* property_key) {
    if (!ctx || !modalias || !property_key || property_key[0] == '\0') {
        return nullptr;
    }

    const char* result = nullptr;

    // Iterate through entries in file order so later matching records override earlier ones,
    // matching systemd hwdb precedence. Returned pointers refer directly to immutable entry
    // storage and remain valid until hwdb_sensor_free(ctx).
    for (const auto& entry : ctx->entries) {
        auto it = entry.properties.find(property_key);
        if (it == entry.properties.end()) {
            continue;
        }

        bool matched = false;
        for (const auto& match_pattern : entry.matches) {
            if (fnmatch(match_pattern.c_str(), modalias, 0) == 0) {
                matched = true;
                break;
            }
        }

        if (matched) {
            // Per hwdb(7), an empty value unsets any previously matched property value.
            result = it->second.empty() ? nullptr : it->second.c_str();
        }
    }

    return result;
}
