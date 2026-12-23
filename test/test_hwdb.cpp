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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>

static int g_failures = 0;

static void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL (line " << line << "): " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

static void check_str_eq(const char* actual, const char* expected, const char* label, int line) {
    if (expected == nullptr) {
        if (actual != nullptr) {
            std::cerr << "FAIL (line " << line << "): " << label
                      << " expected NULL, got \"" << actual << "\"\n";
            ++g_failures;
        }
        return;
    }
    if (actual == nullptr || std::strcmp(actual, expected) != 0) {
        std::cerr << "FAIL (line " << line << "): " << label
                  << " expected \"" << expected << "\", got "
                  << (actual ? std::string("\"") + actual + "\"" : "NULL") << "\n";
        ++g_failures;
    }
}

#define CHECK_STR_EQ(actual, expected) check_str_eq((actual), (expected), #actual, __LINE__)

static bool file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int run_self_tests(const char* real_hwdb_path) {
    // 1. Write synthetic hwdb exercising parser edge cases
    const char* tmp_path = "/tmp/test_libhwdb_sensor_unit.hwdb";
    {
        std::ofstream out(tmp_path);
        out << "# Top-level comment\n"
            << "   # Indented comment\n"
            << " ACCEL_MOUNT_MATRIX=9, 9, 9; 9, 9, 9; 9, 9, 9\n" // stray property without match
            << "\n"
            << "sensor:modalias:acpi:ORPHAN:*\n"
            << "\n" // blank line must discard orphan match above
            << "sensor:modalias:acpi:TEST0001:*:dmi:*:svnVendor:*:skuX8X61UC#ABA:*   # trailing comment\n"
            << "# Comment between consecutive match lines of the same record\n"
            << "sensor:modalias:acpi:TEST0002:*:dmi:*:svnVendor:*\n"
            << " ACCEL_MOUNT_MATRIX = 0, 1, 0; 1, 0, 0; 0, 0, 1\r\n"
            << " ACCEL_LOCATION=display\n"
            << " CUSTOM_HASH=foo#bar\n"
            << "\n"
            << "# Later record overrides earlier property and unsets another\n"
            << "sensor:modalias:acpi:TEST0002:*:dmi:*:svnVendor:pnOverride:*\n"
            << " ACCEL_MOUNT_MATRIX=-1, 0, 0; 0, -1, 0; 0, 0, 1\n"
            << " ACCEL_LOCATION=\n"
            << "\n"
            << "sensor:accel-base:modalias:platform:cros-ec-accel:*\n"
            << " ACCEL_MOUNT_MATRIX=-1, 0, 0; 0, 1, 0; 0, 0, 1\n"
            << "sensor:accel-display:modalias:platform:cros-ec-accel:*\n"
            << " ACCEL_MOUNT_MATRIX=-1, 0, 0; 0, -1, 0; 0, 0, -1\n";
    }

    // Reject directory and nonexistent files
    CHECK(hwdb_sensor_init("/tmp") == nullptr);
    CHECK(hwdb_sensor_init("/tmp/definitely_does_not_exist_hwdb_12345") == nullptr);
    CHECK(hwdb_sensor_init("") == nullptr);

    hwdb_sensor_context* ctx = hwdb_sensor_init(tmp_path);
    CHECK(ctx != nullptr);
    if (ctx) {
        // Orphan match before blank line must NOT inherit next record
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, "sensor:modalias:acpi:ORPHAN::dmi:bvnBIOS:svnVendor:", "ACCEL_MOUNT_MATRIX"), nullptr);

        // Literal '#' in DMI SKU must be preserved while trailing "  # comment" is stripped
        const char* m1 = "sensor:modalias:acpi:TEST0001::dmi:bvnBIOS:svnVendor:pnWorkstation:skuX8X61UC#ABA:";
        const char* p_matrix = hwdb_sensor_get_property(ctx, m1, "ACCEL_MOUNT_MATRIX");
        CHECK_STR_EQ(p_matrix, "0, 1, 0; 1, 0, 0; 0, 0, 1");

        // Property values containing '#' must not be truncated
        const char* p_hash = hwdb_sensor_get_property(ctx, m1, "CUSTOM_HASH");
        CHECK_STR_EQ(p_hash, "foo#bar");

        // Pointer lifetime: previous returned pointer must remain valid after subsequent queries
        CHECK_STR_EQ(p_matrix, "0, 1, 0; 1, 0, 0; 0, 0, 1");

        // Match after interleaved comment line works
        const char* m2_base = "sensor:modalias:acpi:TEST0002::dmi:bvnBIOS:svnVendor:pnNormal:";
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, m2_base, "ACCEL_MOUNT_MATRIX"), "0, 1, 0; 1, 0, 0; 0, 0, 1");
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, m2_base, "ACCEL_LOCATION"), "display");

        // Later record overrides ACCEL_MOUNT_MATRIX and unsets ACCEL_LOCATION
        const char* m2_override = "sensor:modalias:acpi:TEST0002::dmi:bvnBIOS:svnVendor:pnOverride:";
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, m2_override, "ACCEL_MOUNT_MATRIX"), "-1, 0, 0; 0, -1, 0; 0, 0, 1");
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, m2_override, "ACCEL_LOCATION"), nullptr);

        // Labeled match differentiation
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, "sensor:accel-base:modalias:platform:cros-ec-accel:dmi:", "ACCEL_MOUNT_MATRIX"),
                     "-1, 0, 0; 0, 1, 0; 0, 0, 1");
        CHECK_STR_EQ(hwdb_sensor_get_property(ctx, "sensor:accel-display:modalias:platform:cros-ec-accel:dmi:", "ACCEL_MOUNT_MATRIX"),
                     "-1, 0, 0; 0, -1, 0; 0, 0, -1");

        // First returned pointer is STILL valid after all the queries above
        CHECK_STR_EQ(p_matrix, "0, 1, 0; 1, 0, 0; 0, 0, 1");

        hwdb_sensor_free(ctx);
    }
    std::remove(tmp_path);

    // 2. Test modalias construction (colon preservation, trimming, label support)
    CHECK(hwdb_sensor_build_modalias(nullptr) == nullptr);
    CHECK(hwdb_sensor_build_modalias("") == nullptr);
    CHECK(hwdb_sensor_build_modalias("   \n") == nullptr);

    char* built_acpi = hwdb_sensor_build_modalias("acpi:BOSC0200:\n");
    CHECK(built_acpi != nullptr);
    if (built_acpi) {
        std::string s(built_acpi);
        // Must contain "::dmi:" (the trailing ':' from acpi:BOSC0200: PLUS the ':' separator!)
        CHECK(s.find("sensor:modalias:acpi:BOSC0200::dmi:") == 0);
        free(built_acpi);
    }

    char* built_plat = hwdb_sensor_build_modalias("platform:HID-SENSOR-200073");
    CHECK(built_plat != nullptr);
    if (built_plat) {
        std::string s(built_plat);
        CHECK(s.find("sensor:modalias:platform:HID-SENSOR-200073:dmi:") == 0);
        free(built_plat);
    }

    char* built_labeled = hwdb_sensor_build_modalias_with_label("platform:cros-ec-accel", "accel-base");
    CHECK(built_labeled != nullptr);
    if (built_labeled) {
        std::string s(built_labeled);
        CHECK(s.find("sensor:accel-base:modalias:platform:cros-ec-accel:dmi:") == 0);
        free(built_labeled);
    }

    char* built_empty_label = hwdb_sensor_build_modalias_with_label("i2c:bmc150_accel", "");
    CHECK(built_empty_label != nullptr);
    if (built_empty_label) {
        std::string s(built_empty_label);
        CHECK(s.find("sensor:modalias:i2c:bmc150_accel:dmi:") == 0);
        free(built_empty_label);
    }

    // 3. Test against real 60-sensor.hwdb if provided or found in tree
    const char* hwdb_candidates[] = {
        real_hwdb_path,
        "../../../device/generic/common/ids/60-sensor.hwdb",
        "../../device/generic/common/ids/60-sensor.hwdb",
        "device/generic/common/ids/60-sensor.hwdb",
    };
    const char* found_hwdb = nullptr;
    for (const char* p : hwdb_candidates) {
        if (p && file_exists(p)) {
            found_hwdb = p;
            break;
        }
    }

    if (found_hwdb) {
        std::cout << "Running real 60-sensor.hwdb tests against: " << found_hwdb << "\n";
        hwdb_sensor_context* rctx = hwdb_sensor_init(found_hwdb);
        CHECK(rctx != nullptr);
        if (rctx) {
            // Single-HID ACPI Acer Spin 1 (notice "::dmi:")
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:modalias:acpi:BOSC0200::dmi:bvnInsyde:svnAcer:pnSpinSP111-32N:rnAlien_AP:",
                "ACCEL_MOUNT_MATRIX"),
                "0, 1, 0; 1, 0, 0; 0, 0, 1");

            // HID+CID ACPI ASUS T100TA
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:modalias:acpi:INVN6500:INVN6500::dmi:bvnAMI:svnASUSTeKCOMPUTERINC.:pnT100TA:rnT100TA:",
                "ACCEL_MOUNT_MATRIX"),
                "1, 0, 0; 0, -1, 0; 0, 0, 1");

            // Dell HID sensor matched by :sku (sets ACCEL_LOCATION=base)
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:modalias:platform:HID-SENSOR-200073:dmi:bvnDellInc.:svnDellInc.:pnLatitude:sku08A8:",
                "ACCEL_LOCATION"),
                "base");

            // Chromebook cros-ec-accel base vs display
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:accel-base:modalias:platform:cros-ec-accel:dmi:svnGoogle:pnHatch:",
                "ACCEL_MOUNT_MATRIX"),
                "-1, 0, 0; 0, 1, 0; 0, 0, 1");
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:accel-display:modalias:platform:cros-ec-accel:dmi:svnGoogle:pnHatch:",
                "ACCEL_MOUNT_MATRIX"),
                "-1, 0, 0; 0, -1, 0; 0, 0, -1");

            // Lenovo Yoga 300-11IBR i2c base sensor (both matrix and location)
            const char* yoga_base = "sensor:modalias:i2c:bmc150_accel:dmi:bvnLENOVO:svnLENOVO:pn80M1:pvrLenovoYoga300-11IBR:";
            CHECK_STR_EQ(hwdb_sensor_get_property(rctx, yoga_base, "ACCEL_MOUNT_MATRIX"), "1, 0, 0; 0, 1, 0; 0, 0, -1");
            CHECK_STR_EQ(hwdb_sensor_get_property(rctx, yoga_base, "ACCEL_LOCATION"), "base");

            // Lenovo Miix 320 (match line after interleaved '#' comments)
            CHECK_STR_EQ(hwdb_sensor_get_property(
                rctx,
                "sensor:modalias:acpi:BOSC0200::dmi:bvnLENOVO:svnLENOVO:pn80XF:pvrLenovoMIIX320:",
                "ACCEL_MOUNT_MATRIX"),
                "0, -1, 0; -1, 0, 0; 0, 0, 1");

            hwdb_sensor_free(rctx);
        }
    }

    if (g_failures == 0) {
        std::cout << "All libhwdb-sensor unit tests PASSED!\n";
        return 0;
    }
    std::cerr << g_failures << " test(s) FAILED!\n";
    return 1;
}

int main(int argc, char** argv) {
    if (argc == 1) {
        return run_self_tests(nullptr);
    }
    if (std::strcmp(argv[1], "--self-test") == 0) {
        return run_self_tests(argc > 2 ? argv[2] : nullptr);
    }
    if (argc < 3) {
        std::cerr << "Usage:\n"
                  << "  " << argv[0] << " [--self-test [60-sensor.hwdb]]\n"
                  << "  " << argv[0] << " <hwdb_path> <sensor_modalias_or_full_key> [property_key] [label]\n"
                  << "Examples:\n"
                  << "  " << argv[0] << " 60-sensor.hwdb \"acpi:BOSC0200:\" ACCEL_MOUNT_MATRIX\n"
                  << "  " << argv[0] << " 60-sensor.hwdb \"sensor:modalias:acpi:BOSC0200::dmi:*:svnAcer:pnSpin1:rnAlien_AP:\" ACCEL_MOUNT_MATRIX\n";
        return 1;
    }

    const char* hwdb_path = argv[1];
    const char* modalias = argv[2];
    const char* property_key = (argc > 3) ? argv[3] : "ACCEL_MOUNT_MATRIX";
    const char* label = (argc > 4) ? argv[4] : nullptr;

    hwdb_sensor_context* ctx = hwdb_sensor_init(hwdb_path);
    if (!ctx) {
        std::cerr << "Failed to initialize hwdb parser with path: " << hwdb_path << "\n";
        return 1;
    }

    char* built_modalias = nullptr;
    const char* lookup_key = modalias;
    if (std::strncmp(modalias, "sensor:", 7) != 0 && std::strncmp(modalias, "evdev:", 6) != 0) {
        built_modalias = hwdb_sensor_build_modalias_with_label(modalias, label);
        if (!built_modalias) {
            std::cerr << "Failed to build full modalias string.\n";
            hwdb_sensor_free(ctx);
            return 1;
        }
        lookup_key = built_modalias;
        std::cout << "Built modalias string: " << lookup_key << "\n";
    }

    const char* value = hwdb_sensor_get_property(ctx, lookup_key, property_key);
    if (value) {
        std::cout << "Match found!\n";
        std::cout << property_key << "=" << value << "\n";
    } else {
        std::cout << "No match found for modalias: " << lookup_key << "\n";
    }

    free(built_modalias);
    hwdb_sensor_free(ctx);
    return 0;
}
