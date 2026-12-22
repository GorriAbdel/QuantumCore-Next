#include "log.hpp"

#include <reshade.hpp>

#include <string>

namespace qcn::log {
namespace {

void Emit(reshade::log::level lvl, std::string_view msg) {
  std::string line("[QuantumCore-Next] ");
  line.append(msg);
  reshade::log::message(lvl, line.c_str());
}

}  // namespace

void Info(std::string_view msg) { Emit(reshade::log::level::info, msg); }
void Warn(std::string_view msg) { Emit(reshade::log::level::warning, msg); }
void Error(std::string_view msg) { Emit(reshade::log::level::error, msg); }

std::string Ptr(const void* p) {
  return std::format("{:#x}", reinterpret_cast<uintptr_t>(p));
}

}  // namespace qcn::log
