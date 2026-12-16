// SPDX-License-Identifier: GPL-3.0-or-later
// First-failure diagnostics for the Vulkan side (declared in nxrt/diag.h).
//
// A run that dies of VK_ERROR_DEVICE_LOST usually earned it earlier: an allocation that failed under memory pressure, a swapchain
// that could not be recreated, a descriptor pool that ran out. By the time the device is lost those results are long gone from the
// log (or drowned in it), and the report only names the symptom. This keeps the first unexpected Vulkan result and the first device
// loss - separately, so an earlier recoverable error cannot mask the loss - and renders them as a dump section, registered with
// diag_add_report by the graphics device.
//
// Ported from metrist38/fefw-recomp 6801ad0 (`gpu_diag.cpp`, GPL-3.0-or-later); the Windows-only parts (frame counters, NVN submit
// summary, Toolhelp thread walk) are left out: this file has to link into the core library on every platform.
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>

#include "nxrt/diag.h"
#include "nxrt/log.h"
#include "nxrt/os.h"

namespace nxrt {
namespace {

const auto g_t0 = std::chrono::steady_clock::now();

uint64_t ms_since_start() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_t0).count());
}

struct Failure {
    bool set = false;
    int result = 0;
    std::string where;
    uint64_t ms = 0;
    uint64_t tid = 0;
};
Failure g_first;      // the first unexpected result that is not a device loss
Failure g_lost;       // the first device loss, kept apart so an earlier OOM cannot mask it
std::mutex g_mu;
bool g_logged_first = false, g_logged_lost = false;

// VK_SUCCESS is 0 and Vulkan errors are negative: this file needs no Vulkan header. Only the values a runtime can see are named.
const char* result_name(int r) {
    switch (r) {
        case 0: return "VK_SUCCESS";
        case 1: return "VK_NOT_READY";
        case 2: return "VK_TIMEOUT";
        case 5: return "VK_INCOMPLETE";
        case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case -2: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case -3: return "VK_ERROR_INITIALIZATION_FAILED";
        case -4: return "VK_ERROR_DEVICE_LOST";
        case -5: return "VK_ERROR_MEMORY_MAP_FAILED";
        case -6: return "VK_ERROR_LAYER_NOT_PRESENT";
        case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case -8: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case -10: return "VK_ERROR_TOO_MANY_OBJECTS";
        case -11: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case -12: return "VK_ERROR_FRAGMENTED_POOL";
        case -13: return "VK_ERROR_UNKNOWN";
        case -1000000000: return "VK_ERROR_SURFACE_LOST_KHR";
        case -1000001004: return "VK_ERROR_OUT_OF_DATE_KHR";
        case -1000069000: return "VK_ERROR_OUT_OF_POOL_MEMORY";
        case -1000072003: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case -1000161000: return "VK_ERROR_FRAGMENTATION";
        case -1000255000: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
        case 1000001003: return "VK_SUBOPTIMAL_KHR";
        default: return "a Vulkan error";
    }
}

// Results a healthy run produces on purpose: resizes, a lost surface, a fence that was not ready yet.
bool expected(int r) {
    switch (r) {
        case 0:
        case 1:
        case 2:
        case 5:
        case 1000001003:
        case -1000001004:
        case -1000000000:
            return true;
        default:
            return false;
    }
}

void format_failure(char* b, size_t n, const char* label, const Failure& f) {
    std::snprintf(b, n, "  %s: %s (%d) at %s, thread %llu, +%.2f s\n", label, result_name(f.result), f.result, f.where.c_str(),
                  static_cast<unsigned long long>(f.tid), static_cast<double>(f.ms) / 1000.0);
}

}  // namespace

void diag_note_vk_failure(int result, const char* where) {
    if (expected(result)) return;
    const std::lock_guard<std::mutex> lk(g_mu);
    Failure* slot = result == -4 ? &g_lost : &g_first;
    bool* logged = result == -4 ? &g_logged_lost : &g_logged_first;
    if (slot->set) return;
    slot->set = true;
    slot->result = result;
    slot->where = where ? where : "";
    slot->ms = ms_since_start();
    slot->tid = static_cast<uint64_t>(os::current_thread_id());
    if (!*logged) {
        *logged = true;
        NXLOG_E("gpu", "first %s: %s (%d) at %s, thread %llu, +%.2f s", result == -4 ? "device loss" : "Vulkan failure", result_name(result), result,
                slot->where.c_str(), static_cast<unsigned long long>(slot->tid), static_cast<double>(slot->ms) / 1000.0);
    }
}

std::string diag_vk_failure_report() {
    const std::lock_guard<std::mutex> lk(g_mu);
    std::string t = "GPU failures\n";
    char b[512];
    if (g_first.set) {
        format_failure(b, sizeof b, "first unexpected Vulkan failure", g_first);
        t += b;
    } else {
        t += "  first unexpected Vulkan failure: none seen\n";
    }
    if (g_lost.set) {
        format_failure(b, sizeof b, "first device loss", g_lost);
        t += b;
    } else {
        t += "  first device loss: none seen\n";
    }
    return t;
}

}  // namespace nxrt
