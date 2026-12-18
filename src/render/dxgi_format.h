#pragma once

#include <dxgiformat.h>

namespace nr::render {

// "R16G16B16A16_FLOAT" etc. (without the DXGI_FORMAT_ prefix).
const char* FormatName(DXGI_FORMAT format);

}  // namespace nr::render
