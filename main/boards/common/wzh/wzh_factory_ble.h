#ifndef WZH_FACTORY_BLE_H_
#define WZH_FACTORY_BLE_H_

#include <functional>
#include <string_view>

#include <host/ble_uuid.h>

namespace wzh {

class AudioStore;

void ConfigureFactoryBle(AudioStore& store, const std::function<bool()>& interaction_busy);
// The mini program owns the NimBLE host. Register before starting that host.
std::string_view RegisterFactoryBle();
void StopFactoryBleBeforeHost();
void ResetFactoryBleConnection();
const ble_uuid128_t& FactoryBleUuid();

}  // namespace wzh

#endif
