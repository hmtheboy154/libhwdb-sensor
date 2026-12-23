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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include "smbios.h"

// Kernel drivers/firmware/dmi-id.c ascii_filter equivalent
static void ascii_filter(std::string& d, const char* s) {
    if (!s) return;
    for (; *s; s++) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c > ' ' && c < 127 && c != ':') {
            d += static_cast<char>(c);
        }
    }
}

static std::string trim_copy(const char* str) {
    if (!str) return "";
    std::string s(str);
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

static bool get_dmi_data_sysfs(const char* path, uint8_t** buffer, size_t* size) {
    char fileName[256];
    snprintf(fileName, sizeof(fileName), "%s/DMI", path);
    struct stat info;
    if (stat(fileName, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 0 || info.st_size > 16 * 1024 * 1024) {
        return false;
    }

    size_t dmi_size = static_cast<size_t>(info.st_size);
    *size = dmi_size + 32;
    *buffer = static_cast<uint8_t*>(calloc(1, *size));
    if (*buffer == nullptr) {
        return false;
    }

    FILE* input = fopen(fileName, "rb");
    if (input == nullptr) {
        free(*buffer);
        *buffer = nullptr;
        return false;
    }
    size_t read_dmi = fread(*buffer + 32, 1, dmi_size, input);
    fclose(input);
    if (read_dmi != dmi_size) {
        free(*buffer);
        *buffer = nullptr;
        return false;
    }

    snprintf(fileName, sizeof(fileName), "%s/smbios_entry_point", path);
    input = fopen(fileName, "rb");
    if (input == nullptr) {
        free(*buffer);
        *buffer = nullptr;
        return false;
    }
    size_t read_ep = fread(*buffer, 1, 32, input);
    fclose(input);
    // SMBIOS 3.x entry point is 24 bytes; SMBIOS 2.x entry point is 31 bytes.
    if (read_ep < 24) {
        free(*buffer);
        *buffer = nullptr;
        return false;
    }

    return true;
}

static void append_dmi_field(std::string& out, const char* prefix, bool present, const std::string& value) {
    if (!present) return;
    out += prefix;
    out += value;
    out += ':';
}

static std::string build_dmi_from_smbios() {
    uint8_t* buffer = nullptr;
    size_t size = 0;

    // Attempt to read from sysfs (Android/Linux standard location for raw DMI tables)
    if (!get_dmi_data_sysfs("/sys/firmware/dmi/tables", &buffer, &size)) {
        return "";
    }

    struct ParserContext parser;
    if (smbios_initialize(&parser, buffer, size, SMBIOS_ANY) != SMBERR_OK) {
        free(buffer);
        return "";
    }

    int selected_ver = 0;
    smbios_get_version(&parser, &selected_ver, nullptr);

    struct DmiField {
        bool present = false;
        std::string value;
        void set_filtered(const char* s) {
            if (!s || present) return;
            present = true;
            ascii_filter(value, s);
        }
        void set_literal(const std::string& s) {
            if (present) return;
            present = true;
            value = s;
        }
    };

    DmiField bvn, bvr, bd, br, efr;
    DmiField svn, pn, pvr, sku, pfa;
    DmiField rvn, rn, rvr;
    DmiField cvn, ct, cvr;

    bool has_bios = false;
    bool has_sys = false;
    bool has_board = false;
    bool has_chassis = false;

    const struct Entry* entry = nullptr;
    while (smbios_next(&parser, &entry) == SMBERR_OK) {
        if (entry->type == TYPE_BIOS_INFO && !has_bios) {
            has_bios = true;
            bvn.set_filtered(entry->data.bios_info.Vendor);
            bvr.set_filtered(entry->data.bios_info.BIOSVersion);
            bd.set_filtered(entry->data.bios_info.BIOSReleaseDate);
            if (selected_ver >= SMBIOS_2_4 && entry->length >= 0x16) {
                uint8_t maj = entry->data.bios_info.SystemBIOSMajorRelease;
                uint8_t min = entry->data.bios_info.SystemBIOSMinorRelease;
                if (!(maj == 0xFF && min == 0xFF)) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), "%u.%u", maj, min);
                    br.set_literal(buf);
                }
            }
            if (selected_ver >= SMBIOS_2_4 && entry->length >= 0x18) {
                uint8_t maj = entry->data.bios_info.EmbeddedControlerFirmwareMajorRelease;
                uint8_t min = entry->data.bios_info.EmbeddedControlerFirmwareMinorRelease;
                if (!(maj == 0xFF && min == 0xFF)) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), "%u.%u", maj, min);
                    efr.set_literal(buf);
                }
            }
        } else if (entry->type == TYPE_SYSTEM_INFO && !has_sys) {
            has_sys = true;
            svn.set_filtered(entry->data.system_info.Manufacturer);
            pn.set_filtered(entry->data.system_info.ProductName);
            pvr.set_filtered(entry->data.system_info.Version);
            if (selected_ver >= SMBIOS_2_4 && entry->length >= 0x1A) {
                sku.set_filtered(entry->data.system_info.SKUNumber);
            }
            if (selected_ver >= SMBIOS_2_4 && entry->length >= 0x1B) {
                pfa.set_filtered(entry->data.system_info.Family);
            }
        } else if (entry->type == TYPE_BASEBOARD_INFO && !has_board) {
            has_board = true;
            rvn.set_filtered(entry->data.baseboard_info.Manufacturer);
            rn.set_filtered(entry->data.baseboard_info.Product);
            rvr.set_filtered(entry->data.baseboard_info.Version);
        } else if (entry->type == TYPE_SYSTEM_ENCLOSURE && !has_chassis) {
            has_chassis = true;
            cvn.set_filtered(entry->data.system_enclosure.Manufacturer);
            if (entry->length >= 0x06) {
                ct.set_literal(std::to_string(entry->data.system_enclosure.Type & 0x7F));
            }
            cvr.set_filtered(entry->data.system_enclosure.Version);
        }
    }

    free(buffer);

    // Emit fields in the exact order defined by Linux drivers/firmware/dmi-id.c
    std::string result = "dmi:";
    append_dmi_field(result, "bvn", bvn.present, bvn.value);
    append_dmi_field(result, "bvr", bvr.present, bvr.value);
    append_dmi_field(result, "bd",  bd.present,  bd.value);
    append_dmi_field(result, "br",  br.present,  br.value);
    append_dmi_field(result, "efr", efr.present, efr.value);
    append_dmi_field(result, "svn", svn.present, svn.value);
    append_dmi_field(result, "pn",  pn.present,  pn.value);
    append_dmi_field(result, "pvr", pvr.present, pvr.value);
    append_dmi_field(result, "rvn", rvn.present, rvn.value);
    append_dmi_field(result, "rn",  rn.present,  rn.value);
    append_dmi_field(result, "rvr", rvr.present, rvr.value);
    append_dmi_field(result, "cvn", cvn.present, cvn.value);
    append_dmi_field(result, "ct",  ct.present,  ct.value);
    append_dmi_field(result, "cvr", cvr.present, cvr.value);
    append_dmi_field(result, "sku", sku.present, sku.value);
    append_dmi_field(result, "pfa", pfa.present, pfa.value);

    return result;
}

char* hwdb_sensor_build_modalias_with_label(const char* sensor_modalias, const char* label) {
    std::string clean_modalias = trim_copy(sensor_modalias);
    if (clean_modalias.empty()) {
        return nullptr;
    }

    std::string clean_label = trim_copy(label);
    std::string dmi_modalias;

    // Attempt to read DMI modalias from sysfs first
    std::ifstream dmi_file("/sys/class/dmi/id/modalias");
    if (dmi_file.is_open()) {
        std::getline(dmi_file, dmi_modalias);
        dmi_modalias = trim_copy(dmi_modalias.c_str());
    }

    // Fallback to smbios-parser if sysfs is not available or empty
    if (dmi_modalias.empty()) {
        dmi_modalias = build_dmi_from_smbios();
    }

    // Match systemd 60-sensor.rules verbatim:
    //   sensor:<label>:modalias:$attr{modalias}:$attr{[dmi/id]modalias}
    //   sensor:modalias:$attr{modalias}:$attr{[dmi/id]modalias}
    // Always include the ':' separator between sensor_modalias and dmi_modalias,
    // even when sensor_modalias already ends with ':' (e.g. "acpi:BOSC0200:"),
    // because 60-sensor.hwdb patterns such as "acpi:BOSC0200:*:dmi:..." expect
    // both colons.
    std::string full_modalias = "sensor:";
    if (!clean_label.empty()) {
        full_modalias += clean_label;
        full_modalias += ":";
    }
    full_modalias += "modalias:";
    full_modalias += clean_modalias;
    full_modalias += ":";

    if (!dmi_modalias.empty()) {
        if (dmi_modalias.compare(0, 4, "dmi:") != 0) {
            full_modalias += "dmi:";
        }
        full_modalias += dmi_modalias;
    } else {
        full_modalias += "dmi:";
    }

    return strdup(full_modalias.c_str());
}

char* hwdb_sensor_build_modalias(const char* sensor_modalias) {
    return hwdb_sensor_build_modalias_with_label(sensor_modalias, nullptr);
}
