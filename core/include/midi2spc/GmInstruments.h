#pragma once

#include <string>

namespace midi2spc {

[[nodiscard]] std::string gmInstrumentName(int program);
[[nodiscard]] std::string gmProgramFamilyName(int program);
[[nodiscard]] int gmProgramFamily(int program);

} // namespace midi2spc
