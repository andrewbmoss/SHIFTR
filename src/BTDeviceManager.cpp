#include <BTAdvertisedDeviceCallbacks.h>
#include <BTClientCallbacks.h>
#include <BTDeviceManager.h>
#include <mutex>
#include <Config.h>
#include <DirConManager.h>
#include <TrainerControl.h>
#include <UUIDs.h>
#include <Utils.h>
#include <arduino-timer.h>
#include <Preferences.h>
#include <SettingsManager.h>
#include <Telemetry.h>

std::vector<NimBLEUUID> BTDeviceManager::remoteDeviceFilterUUIDs{};
std::vector<NimBLEAdvertisedDevice> BTDeviceManager::scannedDevices{};
// the list is written by the NimBLE host task and read by the main loop
static std::mutex scannedDevicesMutex;
static constexpr size_t MAX_SCANNED_DEVICES = 24;
static BTAdvertisedDeviceCallbacks advertisedDeviceCallbacks;

bool BTDeviceManager::addScannedDevice(NimBLEAdvertisedDevice* device) {
  std::lock_guard<std::mutex> guard(scannedDevicesMutex);
  for (NimBLEAdvertisedDevice& known : scannedDevices) {
    if (known.getAddress() == device->getAddress()) {
      return false;
    }
  }
  if (scannedDevices.size() >= MAX_SCANNED_DEVICES) {
    // a crowded room must not keep the trainer out: it takes the last slot
    bool isTrainer = (remoteDeviceName != "") && device->haveName() && (device->getName().rfind(remoteDeviceName, 0) == 0);
    if (!isTrainer) {
      return false;
    }
    scannedDevices.back() = NimBLEAdvertisedDevice(*device);
    return true;
  }
  scannedDevices.push_back(NimBLEAdvertisedDevice(*device));
  return true;
}

std::vector<std::string> BTDeviceManager::getScannedDeviceNames() {
  std::lock_guard<std::mutex> guard(scannedDevicesMutex);
  std::vector<std::string> names;
  for (NimBLEAdvertisedDevice& device : scannedDevices) {
    if (device.haveName()) names.push_back(device.getName());
  }
  return names;
}
ServiceManager* BTDeviceManager::serviceManager{};
std::string BTDeviceManager::deviceName;
std::string BTDeviceManager::remoteDeviceName;
std::string BTDeviceManager::connectedDeviceName;
NimBLEClient* BTDeviceManager::nimBLEClient{};
bool BTDeviceManager::connected = false;
volatile bool BTDeviceManager::trainerReady = false;
static volatile bool scanEndPending = false;
// A scan used to run until the trainer turned up, which can be all night. NimBLE keeps every
// scannable advertiser whose scan response it hasn't seen in its own result list, and phones
// change their address every ~15 min, so the list grew until the heap ran out (11-30 crash dump:
// operator new in NimBLEAdvertisedDevice() in the NimBLE host task, alpha.13). A scan of this
// length ends, NimBLE clears its list, and the next scan starts a second later.
constexpr uint32_t TRAINER_SCAN_SECONDS = 30;
bool BTDeviceManager::started = false;
Timer<> BTDeviceManager::scanTimer = timer_create_default();
Timer<> BTDeviceManager::connectTimer = timer_create_default();

// ---------- remembered trainer services ----------
// Zwift reads the DirCon mDNS record (with the "ble-service-uuids" list) when it starts and
// keeps it for the record's TTL (75 min). Up to alpha.13 the list held only the bridge's own
// services until the trainer was connected, so a Zwift started before the trainer woke up never
// offered SHIFTR as a trainer. Now the services, characteristics and readable values of the last
// trainer are saved and recreated at boot: Zwift sees the full trainer straight away, its
// subscriptions are restored when the trainer connects (as after a mid-ride reconnect), and reads
// are answered from the saved values while the trainer is away.
namespace {
const char* const SNAPSHOT_NAMESPACE = "shiftr-v2";
const char* const SNAPSHOT_KEY = "tr_services";
const uint8_t SNAPSHOT_VERSION = 1;
constexpr size_t MAX_CACHED_VALUE = 32;

struct CachedValue {
  NimBLEUUID service;
  NimBLEUUID characteristic;
  std::vector<uint8_t> value;
};
std::mutex valueCacheMutex;
std::vector<CachedValue> valueCache;
volatile bool snapshotDirty = false;
std::string savedSnapshot;

// All GATT traffic to the trainer runs in the main loop. Zwift's requests arrive in the AsyncTCP
// task, and doing the trainer's (blocking) GATT write there collided with the main loop's own
// control-point write: on 12-01 Zwift reconnected mid-race, its subscription waited in
// NimBLERemoteDescriptor::writeValue while the loop was in TrainerControl::sendFTMS, the AsyncTCP
// task missed its 5 s watchdog and the bridge rebooted. Requests are queued here instead.
struct GattRequest {
  bool isWrite;
  bool isRead;                      // refresh of a remembered value
  Characteristic* characteristic;   // notification change: the state is read when it's processed
  NimBLEUUID service;
  NimBLEUUID uuid;
  std::vector<uint8_t> data;
  bool withResponse;
};
std::mutex gattQueueMutex;
std::vector<GattRequest> gattQueue;
constexpr size_t MAX_GATT_QUEUE = 32;

void putUUID(std::string& out, const NimBLEUUID& uuid) {
  const ble_uuid_any_t* native = uuid.getNative();
  if (native->u.type == BLE_UUID_TYPE_16) {
    out += (char)2;
    out.append((const char*)&native->u16.value, 2);
  } else if (native->u.type == BLE_UUID_TYPE_32) {
    out += (char)4;
    out.append((const char*)&native->u32.value, 4);
  } else {
    out += (char)16;
    out.append((const char*)native->u128.value, 16);
  }
}

bool getUUID(const std::string& in, size_t& pos, NimBLEUUID& uuid) {
  if (pos >= in.size()) return false;
  uint8_t length = (uint8_t)in[pos++];
  if (pos + length > in.size()) return false;
  const uint8_t* data = (const uint8_t*)in.data() + pos;
  if (length == 2) {
    uint16_t value;
    memcpy(&value, data, 2);
    uuid = NimBLEUUID(value);
  } else if (length == 4) {
    uint32_t value;
    memcpy(&value, data, 4);
    uuid = NimBLEUUID(value);
  } else if (length == 16) {
    ble_uuid128_t value;
    value.u.type = BLE_UUID_TYPE_128;
    memcpy(value.value, data, 16);
    uuid = NimBLEUUID(&value);
  } else {
    return false;
  }
  pos += length;
  return true;
}

bool getByte(const std::string& in, size_t& pos, uint8_t& value) {
  if (pos >= in.size()) return false;
  value = (uint8_t)in[pos++];
  return true;
}

bool lookupCachedValue(const NimBLEUUID& service, const NimBLEUUID& characteristic, std::vector<uint8_t>& value) {
  std::lock_guard<std::mutex> guard(valueCacheMutex);
  for (CachedValue& cached : valueCache) {
    if ((cached.service == service) && (cached.characteristic == characteristic)) {
      value = cached.value;
      return true;
    }
  }
  return false;
}

void storeCachedValue(const NimBLEUUID& service, const NimBLEUUID& characteristic, const std::vector<uint8_t>& value) {
  if (value.empty() || (value.size() > MAX_CACHED_VALUE)) return;
  std::lock_guard<std::mutex> guard(valueCacheMutex);
  for (CachedValue& cached : valueCache) {
    if ((cached.service == service) && (cached.characteristic == characteristic)) {
      if (cached.value != value) {
        cached.value = value;
        snapshotDirty = true;
      }
      return;
    }
  }
  if (valueCache.size() >= 32) return;
  valueCache.push_back({service, characteristic, value});
  snapshotDirty = true;
}
}  // namespace

std::string BTDeviceManager::buildSnapshot() {
  // [version][name length][name][service count] then per service:
  // [uuid][advertised][characteristic count] and per characteristic [uuid][properties u32][value length][value]
  std::string out;
  out += (char)SNAPSHOT_VERSION;
  std::string name = connectedDeviceName.substr(0, 40);
  out += (char)name.size();
  out += name;
  std::vector<Service*> services;
  for (Service* service : serviceManager->getServices()) {
    if (!service->isInternal()) services.push_back(service);
  }
  if (services.size() > 16) services.resize(16);
  out += (char)services.size();
  for (Service* service : services) {
    putUUID(out, service->UUID);
    out += (char)(service->isAdvertised() ? 1 : 0);
    std::vector<Characteristic*> characteristics = service->getCharacteristics();
    if (characteristics.size() > 24) characteristics.resize(24);
    out += (char)characteristics.size();
    for (Characteristic* characteristic : characteristics) {
      putUUID(out, characteristic->UUID);
      uint32_t properties = characteristic->getProperties();
      out.append((const char*)&properties, 4);
      std::vector<uint8_t> value;
      lookupCachedValue(service->UUID, characteristic->UUID, value);
      out += (char)value.size();
      out.append((const char*)value.data(), value.size());
    }
  }
  return out;
}

void BTDeviceManager::queueNotifyChange(Characteristic* characteristic) {
  std::lock_guard<std::mutex> guard(gattQueueMutex);
  for (GattRequest& request : gattQueue) {
    if (!request.isWrite && (request.characteristic == characteristic)) return;  // already queued
  }
  if (gattQueue.size() >= MAX_GATT_QUEUE) return;
  gattQueue.push_back({false, false, characteristic, NimBLEUUID(), NimBLEUUID(), {}, false});
}

bool BTDeviceManager::queueWrite(const NimBLEUUID& serviceUUID, const NimBLEUUID& characteristicUUID, const std::vector<uint8_t>& data, bool withResponse) {
  if (!trainerReady) return false;
  std::lock_guard<std::mutex> guard(gattQueueMutex);
  if (gattQueue.size() >= MAX_GATT_QUEUE) return false;
  gattQueue.push_back({true, false, nullptr, serviceUUID, characteristicUUID, data, withResponse});
  return true;
}

void BTDeviceManager::processGattQueue() {
  if (!trainerReady) {
    // writes are for the connection that's gone; subscriptions are restored on connect anyway
    std::lock_guard<std::mutex> guard(gattQueueMutex);
    gattQueue.clear();
    return;
  }
  for (int handled = 0; handled < 4; handled++) {
    GattRequest request;
    {
      std::lock_guard<std::mutex> guard(gattQueueMutex);
      if (gattQueue.empty()) return;
      request = gattQueue.front();
      gattQueue.erase(gattQueue.begin());
    }
    if (request.isRead) {
      // one read per loop pass, so refreshing them doesn't hold the loop up
      readBLECharacteristic(request.service, request.uuid);
      return;
    }
    if (request.isWrite) {
      writeBLECharacteristic(request.service, request.uuid, &request.data, request.withResponse);
    } else if (!isPinned(request.characteristic->UUID)) {
      changeBLENotify(request.characteristic, request.characteristic->getSubscriptions().size() == 0);
    }
  }
}

std::vector<uint8_t> BTDeviceManager::readCachedCharacteristic(const NimBLEUUID& serviceUUID, const NimBLEUUID& characteristicUUID) {
  std::vector<uint8_t> value;
  lookupCachedValue(serviceUUID, characteristicUUID, value);
  return value;
}

void BTDeviceManager::saveSnapshotIfChanged() {
  static uint32_t lastSaveAt = 0;
  if (!snapshotDirty || !trainerReady || (serviceManager == nullptr)) return;
  // at most once a minute: values that change (training status) mustn't wear the flash
  if ((lastSaveAt != 0) && (millis() - lastSaveAt < 60000)) return;
  lastSaveAt = millis();
  snapshotDirty = false;
  std::string snapshot = buildSnapshot();
  if (snapshot == savedSnapshot) return;
  Preferences preferences;
  if (preferences.begin(SNAPSHOT_NAMESPACE, false)) {
    preferences.putBytes(SNAPSHOT_KEY, snapshot.data(), snapshot.size());
    preferences.end();
    savedSnapshot = snapshot;
    log_i("Trainer services saved (%d bytes)", (int)snapshot.size());
  }
}

void BTDeviceManager::restoreSnapshot() {
  if (serviceManager == nullptr) return;
  Preferences preferences;
  if (!preferences.begin(SNAPSHOT_NAMESPACE, true)) return;
  size_t length = preferences.getBytesLength(SNAPSHOT_KEY);
  std::string in;
  if ((length > 0) && (length < 4096)) {
    in.resize(length);
    preferences.getBytes(SNAPSHOT_KEY, &in[0], length);
  }
  preferences.end();
  if (in.empty()) return;
  savedSnapshot = in;

  size_t pos = 0;
  uint8_t version, nameLength, serviceCount;
  if (!getByte(in, pos, version) || (version != SNAPSHOT_VERSION) || !getByte(in, pos, nameLength) || (pos + nameLength > in.size())) return;
  std::string name = in.substr(pos, nameLength);
  pos += nameLength;
  std::string filter = SettingsManager::getTrainerDeviceName();
  if (filter.empty() || (name.rfind(filter, 0) != 0)) {
    log_i("Saved trainer services are for '%s', not '%s': not used", name.c_str(), filter.c_str());
    return;
  }
  if (!getByte(in, pos, serviceCount)) return;
  int restored = 0;
  for (uint8_t serviceIndex = 0; serviceIndex < serviceCount; serviceIndex++) {
    NimBLEUUID serviceUUID;
    uint8_t advertised, characteristicCount;
    if (!getUUID(in, pos, serviceUUID) || !getByte(in, pos, advertised) || !getByte(in, pos, characteristicCount)) return;
    // the bridge's own services (FTMS emulation, Zwift's) take precedence
    Service* service = serviceManager->getService(serviceUUID);
    bool skip = (service != nullptr);
    if (!skip) service = new Service(serviceUUID, advertised != 0, false);
    for (uint8_t characteristicIndex = 0; characteristicIndex < characteristicCount; characteristicIndex++) {
      NimBLEUUID characteristicUUID;
      uint32_t properties;
      uint8_t valueLength;
      if (!getUUID(in, pos, characteristicUUID) || (pos + 4 > in.size())) {
        if (!skip) delete service;
        return;
      }
      memcpy(&properties, in.data() + pos, 4);
      pos += 4;
      if (!getByte(in, pos, valueLength) || (pos + valueLength > in.size())) {
        if (!skip) delete service;
        return;
      }
      std::vector<uint8_t> value((const uint8_t*)in.data() + pos, (const uint8_t*)in.data() + pos + valueLength);
      pos += valueLength;
      if (skip) continue;
      service->addCharacteristic(new Characteristic(characteristicUUID, properties));
      if (!value.empty()) {
        std::lock_guard<std::mutex> guard(valueCacheMutex);
        valueCache.push_back({serviceUUID, characteristicUUID, value});
      }
    }
    if (!skip) {
      // added last so the DirCon mDNS record lists it with all its characteristics in place
      serviceManager->addService(service);
      restored++;
    }
  }
  snapshotDirty = false;
  log_i("Restored %d services of '%s'", restored, name.c_str());
  Telemetry::eventf(TelemetryEvent::TRAINER_CONNECTED, "%d services of %s remembered for Zwift", restored, name.c_str());
}
String BTDeviceManager::statusMessage = "";
std::vector<NimBLEUUID> BTDeviceManager::pinnedCharacteristics{};

class BTDeviceServiceManagerCallbacks : public ServiceManagerCallbacks {
  void onCharacteristicSubscriptionChanged(Characteristic* characteristic, bool removed) {
    if (!characteristic->getService()->isInternal()) {
      if (BTDeviceManager::isPinned(characteristic->UUID)) {
        // the bridge itself needs this one, it stays subscribed for the whole connection
        return;
      }
      // usually called in the AsyncTCP task: the main loop makes the GATT call
      BTDeviceManager::queueNotifyChange(characteristic);
    }
  };
};

void BTDeviceManager::onBLENotify(BLERemoteCharacteristic* pBLERemoteCharacteristic, uint8_t* pData, size_t length, bool isNotify) {
  TrainerControl::onNotify(pBLERemoteCharacteristic->getUUID(), pData, length);
  DirConManager::notifyDirConCharacteristic(pBLERemoteCharacteristic->getUUID(), pData, length);
}

std::vector<NimBLEAdvertisedDevice>* BTDeviceManager::getScannedDevices() {
  return &scannedDevices;
}

bool BTDeviceManager::start() {
  if (!started) {
    {
      std::lock_guard<std::mutex> guard(scannedDevicesMutex);
      scannedDevices.clear();
      // reserved once: push_back below the cap never reallocates, so pointers into the list stay valid
      scannedDevices.reserve(MAX_SCANNED_DEVICES);
    }
    if (serviceManager == nullptr) {
      return false;
    }
    serviceManager->subscribeCallbacks(new BTDeviceServiceManagerCallbacks);
    NimBLEDevice::setScanFilterMode(CONFIG_BTDM_SCAN_DUPL_TYPE_DATA_DEVICE);
    NimBLEDevice::setScanDuplicateCacheSize(200);
    NimBLEDevice::init(deviceName);
    started = true;
    startScan();
    return true;
  }
  return false;
}

void BTDeviceManager::stop() {
  connected = false;
  started = false;
  connectTimer.cancel();
  stopScan();
}

void BTDeviceManager::update() {
  if (scanEndPending) {
    scanEndPending = false;
    if (!released) handleScanEnd();
  }
  scanTimer.tick();
  connectTimer.tick();
  processGattQueue();
  saveSnapshotIfChanged();
  if (connected) {
    if (nimBLEClient != nullptr) {
      if (!nimBLEClient->isConnected()) {
        connected = false;
        trainerReady = false;
        connectedDeviceName = "";
        TrainerControl::onDisconnected();
        startScan();
      }
    }
  }
}

bool BTDeviceManager::isConnected() {
  return connected;
}

std::string BTDeviceManager::getConnecedDeviceName() {
  return connectedDeviceName;
}

std::string BTDeviceManager::getConnectedAddress() {
  if (connected && (nimBLEClient != nullptr) && nimBLEClient->isConnected()) {
    return nimBLEClient->getPeerAddress().toString();
  }
  return "";
}

int BTDeviceManager::getRssi() {
  if (connected && (nimBLEClient != nullptr) && nimBLEClient->isConnected()) {
    return nimBLEClient->getRssi();
  }
  return 0;
}

bool BTDeviceManager::isStarted() {
  return started;
}

void BTDeviceManager::setLocalDeviceName(const std::string localDeviceName) {
  deviceName = localDeviceName;
}

void BTDeviceManager::setRemoteDeviceNameFilter(const std::string remoteDeviceNameFilter) {
  remoteDeviceName = remoteDeviceNameFilter;
  if (started) {
    if (NimBLEDevice::getScan() != nullptr) {
      if (!NimBLEDevice::getScan()->isScanning()) {
        startScan();
      } else {
        if (BTDeviceManager::getRemoteDevice() != nullptr) {
          stopScan();
        }
      }
    }
  }
}

void BTDeviceManager::setServiceManager(ServiceManager* serviceManager) {
  BTDeviceManager::serviceManager = serviceManager;
}

void BTDeviceManager::addRemoteDeviceFilter(const NimBLEUUID& serviceUUID) {
  remoteDeviceFilterUUIDs.push_back(serviceUUID);
}

NimBLEAdvertisedDevice* BTDeviceManager::getRemoteDevice() {
  std::lock_guard<std::mutex> guard(scannedDevicesMutex);
  if (remoteDeviceName != "") {
    for (size_t deviceIndex = 0; deviceIndex < scannedDevices.size(); deviceIndex++) {
      NimBLEAdvertisedDevice* scannedDevice = &scannedDevices.at(deviceIndex);
      if (scannedDevice->haveName()) {
        if (scannedDevice->getName().rfind(remoteDeviceName, 0) == 0) {
          return &scannedDevices.at(deviceIndex);
        }
      }
    }
  }
  return nullptr;
}

bool BTDeviceManager::connectRemoteDevice(NimBLEAdvertisedDevice* remoteDevice) {
  if (remoteDevice == nullptr) {
    log_e("No trainer selected or trainer not found in scan results");
    statusMessage = "No trainer selected";
    startScan();
    return false;
  }
  pinnedCharacteristics.clear();
  log_i("Connecting to BLE device %s (%s)", remoteDevice->getAddress().toString().c_str(), remoteDevice->getName().c_str());
  stopScan();
  if (nimBLEClient != nullptr) {
    // v1 created a new client on every reconnect and never freed the old one (a few KB each)
    NimBLEDevice::deleteClient(nimBLEClient);
    nimBLEClient = nullptr;
  }
  nimBLEClient = NimBLEDevice::createClient();
  nimBLEClient->setClientCallbacks(new BTClientCallbacks(), true);
  nimBLEClient->setConnectTimeout(BLE_CONNECT_TIMEOUT);
  if (!nimBLEClient->connect(remoteDevice)) {
    log_e("Connection to BLE device failed, error %d", nimBLEClient->getLastError());
    statusMessage = "Connection failed";
    nimBLEClient->disconnect();
    connectedDeviceName = "";
    return false;
  }
  connected = true;
  connectedDeviceName = remoteDevice->getName();
  statusMessage = "Connected to '";
  statusMessage += connectedDeviceName.c_str();
  statusMessage += "'";

  if (serviceManager != nullptr) {
    std::vector<NimBLERemoteService*>* remoteServices = nimBLEClient->getServices(true);
    for (auto remoteService = remoteServices->begin(); remoteService != remoteServices->end(); remoteService++) {
      // if FTMS emulation is enabled skip the FTMS service
      if (!(SettingsManager::isFTMSEnabled() && (*remoteService)->getUUID().equals(NimBLEUUID(FITNESS_MACHINE_SERVICE_UUID)))) {
        Service* service = serviceManager->getService((*remoteService)->getUUID());
        bool isAdvertising = remoteDevice->isAdvertisingService((*remoteService)->getUUID());
        // little hack for service advertising that gets truncated
        if (!isAdvertising) {
          if ((*remoteService)->getUUID().equals(NimBLEUUID(TACX_FEC_PRIMARY_SERVICE_UUID))) {
            isAdvertising = true;
          }
        }
        if (service == nullptr) {
          service = new Service((*remoteService)->getUUID(), isAdvertising, false);
          serviceManager->addService(service);
        }
        service->Advertise = isAdvertising;
        std::vector<NimBLERemoteCharacteristic*>* remoteCharacteristics = (*remoteService)->getCharacteristics(true);
        for (auto remoteCharacterisic = remoteCharacteristics->begin(); remoteCharacterisic != remoteCharacteristics->end(); remoteCharacterisic++) {
          Characteristic* characteristic = service->getCharacteristic((*remoteCharacterisic)->getUUID());
          uint32_t properties = 0;
          if (characteristic == nullptr) {
            characteristic = new Characteristic((*remoteCharacterisic)->getUUID(), getProperties((*remoteCharacterisic)));
            service->addCharacteristic(characteristic);
          }
          characteristic->setProperties(getProperties((*remoteCharacterisic)));
          // Zwift's reads are answered from the cache. A value not known yet is read now; one
          // remembered from the last connection is refreshed later from the queue (reading them
          // all here made the reconnect pause 6.9 s instead of ~4.5 s on 12-02)
          if ((*remoteCharacterisic)->canRead()) {
            std::vector<uint8_t> value;
            if (lookupCachedValue((*remoteService)->getUUID(), (*remoteCharacterisic)->getUUID(), value)) {
              std::lock_guard<std::mutex> guard(gattQueueMutex);
              if (gattQueue.size() < MAX_GATT_QUEUE) {
                gattQueue.push_back({false, true, nullptr, (*remoteService)->getUUID(), (*remoteCharacterisic)->getUUID(), {}, false});
              }
            } else {
              value = (*remoteCharacterisic)->readValue();
              if (!value.empty()) storeCachedValue((*remoteService)->getUUID(), (*remoteCharacterisic)->getUUID(), value);
            }
          }
        }
      }
    }
    TrainerControl::onConnected(nimBLEClient->getService(NimBLEUUID(FITNESS_MACHINE_SERVICE_UUID)) != nullptr,
                                nimBLEClient->getService(NimBLEUUID(TACX_FEC_PRIMARY_SERVICE_UUID)) != nullptr);
    // after a reconnect the trainer forgot all notification subscriptions, restore the ones Zwift still has
    for (Service* service : serviceManager->getServices()) {
      if (service->isInternal()) {
        continue;
      }
      for (Characteristic* characteristic : service->getCharacteristics()) {
        if ((characteristic->getSubscriptions().size() > 0) && !isPinned(characteristic->UUID)) {
          changeBLENotify(characteristic, false);
        }
      }
    }
    // discovery and setup finished: the power meter may use the radio now
    trainerReady = true;
    snapshotDirty = true;
  } else {
    log_e("Connection to BLE device failed, service manager not available");
    nimBLEClient->disconnect();
    connectedDeviceName = "";
    return false;
  }
  return true;
}

bool BTDeviceManager::released = false;

void BTDeviceManager::release() {
  log_i("Releasing the trainer");
  released = true;
  trainerReady = false;
  connectTimer.cancel();
  stopScan();
  if ((nimBLEClient != nullptr) && nimBLEClient->isConnected()) {
    nimBLEClient->disconnect();
  }
  statusMessage = "Released";
}

void BTDeviceManager::resume() {
  if (!released) return;
  log_i("Taking the trainer back");
  released = false;
  startScan();
}

bool BTDeviceManager::isReleased() { return released; }
bool BTDeviceManager::isTrainerReady() { return trainerReady && connected; }

void BTDeviceManager::startScan() {
  if (released) {
    scanTimer.cancel();
    return;
  }
  if (started) {
    connectTimer.cancel();
    // one scan task only. start() and setRemoteDeviceNameFilter() both call this at boot; the
    // second task used to find the first one's scan running and, since alpha.11 keeps retrying
    // in that case, waited until the trainer was found, started another scan and so scheduled
    // a second connect that replaced the fresh connection (11-28: connected twice in 4 s)
    scanTimer.cancel();
    scanTimer.every(BLE_SCAN_INTERVAL, BTDeviceManager::doScan);
  } else {
    scanTimer.cancel();
  }
}

void BTDeviceManager::stopScan() {
  log_i("Stopping BLE scan...");
  statusMessage = "Disconnected";
  scanTimer.cancel();
  NimBLEDevice::getScan()->stop();
}

bool BTDeviceManager::doScan(void* argument) {
  if (started) {
    NimBLEScan* nimBLEScanner = NimBLEDevice::getScan();
    if (!nimBLEScanner->isScanning()) {
      log_i("Starting BLE scan...");
      if (nimBLEClient != nullptr) {
        if (nimBLEClient->isConnected()) {
          // a scan was asked for while connected (e.g. another trainer chosen): tell the rest
          // of the bridge, which update() can't do once `connected` is cleared here
          nimBLEClient->disconnect();
          connectedDeviceName = "";
          connected = false;
          trainerReady = false;
          TrainerControl::onDisconnected();
        }
      }
      // one static instance; v1 allocated a new one on every scan start and never freed it
      nimBLEScanner->setAdvertisedDeviceCallbacks(&advertisedDeviceCallbacks, false);
      nimBLEScanner->setActiveScan(true);
      nimBLEScanner->setInterval(97);
      nimBLEScanner->setWindow(37);
      nimBLEScanner->setMaxResults(0);
      {
        std::lock_guard<std::mutex> guard(scannedDevicesMutex);
        scannedDevices.clear();
      }
      if (nimBLEScanner->start(TRAINER_SCAN_SECONDS, BTDeviceManager::onScanEnd, false)) {
        statusMessage = "Scanning...";
        log_i("BLE scan started successfully");
        return false;
      }
    } else {
      // someone else is scanning (power meter pairing, diagnostics probe). Up to alpha.10 this
      // returned false, which removes the timer task: the trainer was then never searched for
      // again until a reboot. Keep the task and try again on the next interval.
      log_w("BLE scan already running, trying again later");
      return true;
    }
  }
  log_e("BLE scan start failed");
  return true;
}

// NimBLE calls this from whichever task stopped the scan (the NimBLE host task from onResult,
// or the power meter task inside NimBLEClient::connect). arduino-timer isn't thread safe, so
// only note it here; update() in the main loop does the follow-up.
void BTDeviceManager::onScanEnd(NimBLEScanResults scanResults) {
  scanEndPending = true;
}

void BTDeviceManager::handleScanEnd() {
  size_t count;
  {
    std::lock_guard<std::mutex> guard(scannedDevicesMutex);
    count = scannedDevices.size();
  }
  log_i("BLE scan finished with %d devices", (int)count);
  if (count <= 0) {
    if (!connected) {
      startScan();
    }
  } else {
    if (!connected) {
      if (getRemoteDevice() == nullptr) {
        // other devices only (the scan timed out): keep looking
        startScan();
      } else {
        connectTimer.cancel();
        connectTimer.every(BLE_CONNECT_INTERVAL, BTDeviceManager::doConnect);
      }
    }
  }
}

bool BTDeviceManager::doConnect(void* argument) {
  log_i("Starting BLE connection...");
  if (connected && (nimBLEClient != nullptr) && nimBLEClient->isConnected()) {
    // already connected (a leftover connect task): never replace a working connection
    log_w("Trainer already connected, connect task dropped");
    return false;
  }
  if (started) {
    statusMessage = "Connecting...";
    if (connectRemoteDevice(getRemoteDevice())) {
      return false;
    }
  }
  log_e("BLE connection failed: Bluetooth device manager not started");
  return true;
}

uint32_t BTDeviceManager::getProperties(NimBLERemoteCharacteristic* remoteCharacteristic) {
  uint32_t returnValue = 0x00;
  if (remoteCharacteristic->canRead()) {
    returnValue = returnValue | READ;
  }
  if (remoteCharacteristic->canWrite() || remoteCharacteristic->canWriteNoResponse()) {
    returnValue = returnValue | WRITE;
  }
  if (remoteCharacteristic->canIndicate() || remoteCharacteristic->canNotify() || remoteCharacteristic->canBroadcast()) {
    returnValue = returnValue | NOTIFY;
  }
  return returnValue;
}

bool BTDeviceManager::writeBLECharacteristic(const NimBLEUUID& serviceUUID, const NimBLEUUID& characteristicUUID, std::vector<uint8_t>* data, bool withResponse) {
  if (!connected) {
    log_e("BLE characteristic write failed: Not connected");
    return false;
  }
  NimBLERemoteService* remoteService = nullptr;
  NimBLERemoteCharacteristic* remoteCharacteristic = nullptr;
  remoteService = nimBLEClient->getService(serviceUUID);
  if (remoteService) {
    remoteCharacteristic = remoteService->getCharacteristic(characteristicUUID);
    if (remoteCharacteristic) {
      if (remoteCharacteristic->canWrite() || remoteCharacteristic->canWriteNoResponse()) {
        // value needs to be copied to this scope as it will be handled asynchronously by another core and NimBLE will only write garbage
        std::vector<uint8_t> valueData;
        for (auto currentByte = data->begin(); currentByte != data->end(); currentByte++) {
          valueData.push_back(*currentByte);
        }
        bool response = withResponse && remoteCharacteristic->canWrite();
        if (!remoteCharacteristic->canWriteNoResponse()) {
          response = true;
        }
        if (remoteCharacteristic->writeValue(valueData, response)) {
          return true;
        }
      } else {
        log_e("BLE characteristic write failed: Remote characteristic not writable");
      }
    } else {
      log_e("BLE characteristic write failed: Remote characteristic not found");
    }
  } else {
    log_e("BLE characteristic write failed: Remote service not found");
  }
  return false;
}

std::vector<uint8_t> BTDeviceManager::readBLECharacteristic(const NimBLEUUID& serviceUUID, const NimBLEUUID& characteristicUUID) {
  std::vector<uint8_t> returnData;
  if (!connected) {
    // trainer away: answer with the value it gave last time, if any
    if (lookupCachedValue(serviceUUID, characteristicUUID, returnData)) return returnData;
    log_e("BLE characteristic read failed: Not connected");
    return returnData;
  }
  NimBLERemoteService* remoteService = nullptr;
  NimBLERemoteCharacteristic* remoteCharacteristic = nullptr;
  remoteService = nimBLEClient->getService(serviceUUID);
  if (remoteService) {
    remoteCharacteristic = remoteService->getCharacteristic(characteristicUUID);
    if (remoteCharacteristic) {
      if (remoteCharacteristic->canRead()) {
        returnData = remoteCharacteristic->readValue();
        if (returnData.empty()) {
          lookupCachedValue(serviceUUID, characteristicUUID, returnData);
        } else {
          storeCachedValue(serviceUUID, characteristicUUID, returnData);
        }
      } else {
        log_e("BLE characteristic read failed: Remote characteristic not readable");
      }
    } else {
      log_e("BLE characteristic read failed: Remote characteristic not found");
    }
  } else {
    log_e("BLE characteristic read failed: Remote service not found");
  }
  return returnData;
}

bool BTDeviceManager::changeBLENotify(Characteristic* characteristic, bool remove) {
  if (!connected) {
    log_e("BLE characteristic change notify failed: Not connected");
    return false;
  }
  NimBLERemoteService* remoteService = nullptr;
  NimBLERemoteCharacteristic* remoteCharacteristic = nullptr;
  remoteService = nimBLEClient->getService(characteristic->getService()->UUID);
  if (remoteService) {
    remoteCharacteristic = remoteService->getCharacteristic(characteristic->UUID);
    if (remoteCharacteristic) {
      if (remoteCharacteristic->canNotify() || remoteCharacteristic->canIndicate()) {
        if (!remove) {
          // indicate-only characteristics (e.g. FTMS control point) need an indication subscription;
          // the CCCD write must be confirmed (Saris ignores unconfirmed ones)
          return remoteCharacteristic->subscribe(remoteCharacteristic->canNotify(), onBLENotify, true);
        } else {
          return remoteCharacteristic->unsubscribe(true);
        }
      } else {
        log_e("BLE characteristic change notify failed: Remote characteristic %s can't notify nor indicate", characteristic->UUID.to128().toString().c_str());
      }
    } else {
      log_e("BLE characteristic change notify failed: Remote characteristic %s not found", characteristic->UUID.to128().toString().c_str());
    }
  } else {
    log_e("BLE characteristic change notify failed: Remote service for characteristic %s not found", characteristic->UUID.to128().toString().c_str());
  }
  return false;
}

bool BTDeviceManager::subscribeRemote(const NimBLEUUID& serviceUUID, const NimBLEUUID& characteristicUUID) {
  if (!connected || (nimBLEClient == nullptr)) {
    return false;
  }
  NimBLERemoteService* remoteService = nimBLEClient->getService(serviceUUID);
  if (remoteService == nullptr) {
    log_w("Trainer has no service %s", serviceUUID.toString().c_str());
    return false;
  }
  NimBLERemoteCharacteristic* remoteCharacteristic = remoteService->getCharacteristic(characteristicUUID);
  if (remoteCharacteristic == nullptr) {
    log_w("Trainer has no characteristic %s", characteristicUUID.toString().c_str());
    return false;
  }
  if (remoteCharacteristic->getDescriptor(NimBLEUUID((uint16_t)0x2902)) == nullptr) {
    // NimBLE would report success without subscribing anything
    log_e("Trainer characteristic %s has no notification descriptor (CCCD)", characteristicUUID.toString().c_str());
    return false;
  }
  bool result = false;
  // write the CCCD *with* response: the spec requires it and Saris trainers ignore it otherwise
  if (remoteCharacteristic->canNotify()) {
    result = remoteCharacteristic->subscribe(true, onBLENotify, true);
  } else if (remoteCharacteristic->canIndicate()) {
    result = remoteCharacteristic->subscribe(false, onBLENotify, true);
  }
  if (result) {
    if (!isPinned(characteristicUUID)) {
      pinnedCharacteristics.push_back(characteristicUUID);
    }
    log_i("Subscribed to trainer characteristic %s", characteristicUUID.toString().c_str());
  } else {
    log_e("Subscribing to trainer characteristic %s failed", characteristicUUID.toString().c_str());
  }
  return result;
}

bool BTDeviceManager::isPinned(const NimBLEUUID& characteristicUUID) {
  for (const NimBLEUUID& uuid : pinnedCharacteristics) {
    if (uuid.equals(characteristicUUID)) {
      return true;
    }
  }
  return false;
}

void BTDeviceManager::forceReconnect() {
  log_i("Forcing trainer reconnect");
  if ((nimBLEClient != nullptr) && nimBLEClient->isConnected()) {
    // the disconnect callback starts a new scan, which reconnects to the selected trainer
    nimBLEClient->disconnect();
  } else {
    stopScan();
    startScan();
  }
}

String BTDeviceManager::getStatusMessage() {
  return statusMessage;
}