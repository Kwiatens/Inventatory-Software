// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

#include "label_printer/core/LabelPrinterPrivate.h"

#include "core/inventory/InventoryInternals.h"
#include "core/parts/PartDescriptor.h"
#include "ui/shared/AppUiShared.h"

namespace inventatory {

using namespace std;

namespace label_printer_detail {

string diodeMainLabelValue(const InventoryItem& item) {
  // The header bar names the type, so print the part number, not a description that repeats it.
  // The distributor's number is not on the part, so the manufacturer number comes first.
  if (const auto mpn = trim(item.vendorMetadata.manufacturerPartNumber); !mpn.empty()) {
    return mpn;
  }
  const auto sku = trim(item.sku);
  if (!sku.empty()) {
    return sku;
  }

  const auto digikeyPartNumber = trim(item.digikeyPartNumber);
  if (!digikeyPartNumber.empty()) {
    return digikeyPartNumber;
  }

  const auto partName = trim(item.partName);
  if (partName.empty()) {
    return item.category;
  }

  const auto cleaned = [&](const string& prefix) -> string {
    if (!startsWithInsensitive(partName, prefix)) {
      return {};
    }
    const auto stripped = trim(partName.substr(prefix.size()));
    return stripped;
  };

  if (const auto stripped = cleaned("tvs diode "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("diode tvs "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("transient voltage suppressor diode "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("schottky diode "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("diode schottky "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("rectifier diode "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("diode rectifier "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("zener diode "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("diode zener "); !stripped.empty()) return stripped;
  if (const auto stripped = cleaned("diode "); !stripped.empty()) return stripped;

  return partName;
}

bool isIcLikeItem(const InventoryItem& item) {
  if (categoryContains(item, {"integrated circuit",
                              "integrated circuits",
                              "mcu",
                              "microcontroller",
                              "memory",
                              "logic",
                              "amplifier",
                              "comparator",
                              "reference",
                              "regulator",
                              "power management",
                              "pmic",
                              "sensor",
                              "interface",
                              "transceiver",
                              "oscillator",
                              "clock",
                              "timer",
                              "converter",
                              "data acquisition",
                              "charger",
                              "supervisor",
                              "protection",
                              "driver",
                              "codec",
                              "audio",
                              "power path",
                              "load switch",
                              "gate driver",
                              "motor driver",
                              "h-bridge"})) {
    return true;
  }

  return itemTextContains(item, {"integrated circuit",
                                 "integrated circuits",
                                 "microcontroller",
                                 "microprocessor",
                                 "power management ic",
                                 "pmic",
                                 "buck converter",
                                 "boost converter",
                                 "buck-boost",
                                 "buck boost",
                                 "dc-dc converter",
                                 "switching regulator",
                                 "low dropout",
                                 "ldo",
                                 "voltage regulator",
                                 "op amp",
                                 "op-amp",
                                 "operational amplifier",
                                 "instrumentation amplifier",
                                 "comparator",
                                 "voltage reference",
                                 "logic buffer",
                                 "logic gate",
                                 "logic inverter",
                                 "flip-flop",
                                 "flip flop",
                                 "latch",
                                 "mux",
                                 "demux",
                                 "multiplexer",
                                 "demultiplexer",
                                 "transceiver",
                                 "level shifter",
                                 "voltage translator",
                                 "motor driver",
                                 "gate driver",
                                 "h-bridge",
                                 "battery charger",
                                 "load switch",
                                 "voltage supervisor",
                                 "reset ic",
                                 "watchdog",
                                 "temperature sensor",
                                 "pressure sensor",
                                 "humidity sensor",
                                 "accelerometer",
                                 "gyroscope",
                                 "magnetometer",
                                 "adc",
                                 "dac",
                                 "data converter",
                                 "clock generator",
                                 "oscillator",
                                 "rtc",
                                 "memory",
                                 "flash",
                                 "eeprom",
                                 "sram"});
}

}  // namespace label_printer_detail
}  // namespace inventatory
