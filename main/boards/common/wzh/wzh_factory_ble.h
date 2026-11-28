#pragma once

#include <functional>

namespace wzh {

class AudioStore;
void StartFactoryBle(AudioStore& store, const std::function<bool()>& interaction_busy);

}  // namespace wzh
