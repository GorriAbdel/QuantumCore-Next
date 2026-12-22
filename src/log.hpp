#pragma once
#include <format>
#include <string>
#include <string_view>

namespace qcn::log {

void Info(std::string_view msg);
void Warn(std::string_view msg);
void Error(std::string_view msg);

template <class... Args>
inline void Infof(std::format_string<Args...> fmt, Args&&... args) {
  Info(std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
inline void Warnf(std::format_string<Args...> fmt, Args&&... args) {
  Warn(std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
inline void Errorf(std::format_string<Args...> fmt, Args&&... args) {
  Error(std::format(fmt, std::forward<Args>(args)...));
}

std::string Ptr(const void* p);

}  // namespace qcn::log
