/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

extern "C" {
}

#include "xenia/kernel/xam/user_settings.h"

#include <cstring>
#include <string>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"

namespace {
// Plain base64 (the FFmpeg build in the Xbox app has no libavutil base64).
constexpr char kGvBase64Chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string GvBase64Encode(const uint8_t* data, size_t size) {
  std::string out;
  out.reserve((size + 2) / 3 * 4);
  for (size_t i = 0; i < size; i += 3) {
    uint32_t v = uint32_t(data[i]) << 16;
    if (i + 1 < size) v |= uint32_t(data[i + 1]) << 8;
    if (i + 2 < size) v |= data[i + 2];
    out.push_back(kGvBase64Chars[(v >> 18) & 63]);
    out.push_back(kGvBase64Chars[(v >> 12) & 63]);
    out.push_back(i + 1 < size ? kGvBase64Chars[(v >> 6) & 63] : '=');
    out.push_back(i + 2 < size ? kGvBase64Chars[v & 63] : '=');
  }
  return out;
}

// Returns the decoded size, or -1 on a bad character.
int GvBase64Decode(std::vector<uint8_t>& out, const std::string& in) {
  out.clear();
  uint32_t v = 0;
  int bits = 0;
  for (const char c : in) {
    if (c == '=') break;
    const char* p = std::strchr(kGvBase64Chars, c);
    if (!p || !c) return -1;
    v = (v << 6) | uint32_t(p - kGvBase64Chars);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(uint8_t((v >> bits) & 0xFF));
    }
  }
  return int(out.size());
}
}  // namespace

namespace xe {
namespace kernel {
namespace xam {

UserSetting::UserSetting(const UserSetting& setting) : UserData(setting) {
  setting_id_ = setting.setting_id_;
  setting_source_ = setting.setting_source_;
}

UserSetting::UserSetting(UserSettingId setting_id, UserDataTypes setting_data)
    : UserData(get_type(static_cast<uint32_t>(setting_id)), setting_data),
      setting_id_(setting_id),
      setting_source_(X_USER_PROFILE_SETTING_SOURCE::DEFAULT) {}

UserSetting::UserSetting(const X_USER_PROFILE_SETTING* profile_setting)
    : UserData(UserSetting::get_type(profile_setting->setting_id),
               &profile_setting->data),
      setting_id_(
          static_cast<UserSettingId>(profile_setting->setting_id.get())),
      setting_source_(profile_setting->source) {}

UserSetting::UserSetting(const X_XDBF_GPD_SETTING_HEADER* profile_setting,
                         std::span<const uint8_t> extended_data)
    : UserData(profile_setting->setting_type, &profile_setting->base_data,
               extended_data),
      setting_id_(
          static_cast<UserSettingId>(profile_setting->setting_id.get())),
      setting_source_(X_USER_PROFILE_SETTING_SOURCE::TITLE) {}

std::optional<UserSetting> UserSetting::GetDefaultSetting(uint32_t setting_id) {
  for (const auto& setting : default_setting_values) {
    if (setting.get_setting_id() == setting_id) {
      return std::make_optional<UserSetting>(setting);
    }
  }

  const auto type = UserData::get_type(setting_id);

  switch (type) {
    case X_USER_DATA_TYPE::CONTEXT:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), static_cast<uint32_t>(0));
    case X_USER_DATA_TYPE::INT32:
    case X_USER_DATA_TYPE::UNSET:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), static_cast<int32_t>(0));
    case X_USER_DATA_TYPE::INT64:
    case X_USER_DATA_TYPE::DATETIME:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), static_cast<int64_t>(0));
    case X_USER_DATA_TYPE::DOUBLE:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), 0.0);
    case X_USER_DATA_TYPE::WSTRING:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), std::u16string());
    case X_USER_DATA_TYPE::FLOAT:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), 0.0f);
    case X_USER_DATA_TYPE::BINARY:
      return std::make_optional<UserSetting>(
          static_cast<UserSettingId>(setting_id), std::vector<uint8_t>());
    default:
      assert_always();
  }

  XELOGE("{}: Unknown X_USER_DATA_TYPE: {}", __func__,
         static_cast<uint8_t>(type));
  return std::nullopt;
}

void UserSetting::WriteToGuest(X_USER_PROFILE_SETTING* setting_ptr,
                               uint32_t& extended_data_address) const {
  if (!setting_ptr) {
    return;
  }

  setting_ptr->data = data_;

  if (!requires_additional_data()) {
    return;
  }

  // Keyed off the id, since the caller sized the buffer from the id too
  if (!requires_additional_data(get_setting_id())) {
    return;
  }

  // The caller only reserved max_size bytes for this setting
  const uint32_t max_size = get_max_size(get_setting_id());
  const auto extended_data = get_extended_data();
  const uint32_t size =
      std::min(static_cast<uint32_t>(extended_data.size()), max_size);

  if (size) {
    setting_ptr->data.data.binary.size = size;
    setting_ptr->data.data.binary.ptr = extended_data_address;

    memcpy(kernel_memory()->TranslateVirtual(extended_data_address),
           extended_data.data(), size);
  }

  // Advance even when empty, else the next setting lands in this slot
  extended_data_address += max_size;
}

std::vector<uint8_t> UserSetting::Serialize() const {
  std::vector<uint8_t> data(sizeof(X_XDBF_GPD_SETTING_HEADER) +
                            extended_data_.size());

  X_XDBF_GPD_SETTING_HEADER header = {};

  header.setting_id = static_cast<uint32_t>(setting_id_);
  header.setting_type = data_.type;

  memcpy(&header.base_data, &data_.data, sizeof(X_USER_DATA_UNION));

  // Copy header to vector
  memcpy(data.data(), &header, sizeof(X_XDBF_GPD_SETTING_HEADER));

  memcpy(data.data() + sizeof(X_XDBF_GPD_SETTING_HEADER), extended_data_.data(),
         extended_data_.size());

  return data;
}

std::optional<std::string> UserSetting::SerializeToBase64() const {
  const auto setting_data = Serialize();

  return GvBase64Encode(setting_data.data(), setting_data.size());
}

std::optional<UserSetting> UserSetting::DeserializeBase64(std::string base64) {
  std::vector<uint8_t> setting_out;

  const int out_decode_size = GvBase64Decode(setting_out, base64);

  if (out_decode_size < 0) {
    return std::nullopt;
  }

  const std::span<uint8_t> setting_data =
      std::span<uint8_t>(setting_out.data(), out_decode_size);

  xam::X_XDBF_GPD_SETTING_HEADER header = {};
  std::span<uint8_t> extended_data = {};

  memcpy(&header, setting_data.data(), sizeof(xam::X_XDBF_GPD_SETTING_HEADER));

  extended_data = setting_data.subspan(sizeof(xam::X_XDBF_GPD_SETTING_HEADER));

  const xam::UserSetting setting(&header, extended_data);

  return setting;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
