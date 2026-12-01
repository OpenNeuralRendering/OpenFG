// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "net.hpp"

#include <map>
#include <string>
#include <vector>

namespace ofg {

struct Weights {
    std::vector<uint16_t> wh;
    std::map<std::string, Layer> layers;
};

// throws std::runtime_error
// DL1Net into dl1, DL2Net into *dl2 when given
void load_weights(const std::wstring& dlssg_dll, Weights& dl1, Weights* dl2, std::string& log);

}  // namespace ofg
