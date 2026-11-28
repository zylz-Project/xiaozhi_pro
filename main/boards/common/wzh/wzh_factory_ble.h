#pragma once

namespace wzh {

// Optional commissioning phase before the regular application's Wi-Fi and audio tasks.
void RunFactoryBle();
bool FactoryBleRunning();

}  // namespace wzh
