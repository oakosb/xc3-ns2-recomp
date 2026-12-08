// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <nxrt/cancel.h>
#include <string>

namespace nxrt::ipc { class Service; }

namespace nxrt::services::amiibo {

using Tag = std::array<uint8_t, 540>;
using FindController = std::function<std::wstring()>;
using ScanTag = std::function<std::optional<Tag>(const std::wstring&, nxrt::CancelToken)>;

// Finds a single Switch Pro Controller on Bluetooth HID. The report mode is
// changed only while scanning, then restored before scan() returns.
std::wstring find_controller();
std::optional<Tag> scan(const std::wstring& path, nxrt::CancelToken stop);

// Construct the guest service with its host discovery and scan functions.
std::shared_ptr<ipc::Service> make_nfp_user(FindController find, ScanTag scan);

} // namespace nxrt::services::amiibo
