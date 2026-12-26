// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Matching parts list lines to stock.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/BomFixtures.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomProjectProgress.h"
#include "core/bom/BomPickPlan.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorProvider.h"
#include "import/kicad/KicadBom.h"
#include "ui/shared/ConfirmGuard.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testBomAnalysisHugeDescriptionAndTieBreak() {
  // An item with a megabyte of text and no value parameter must not make every BOM line re-read it.
  InventoryItem huge;
  huge.id = "huge";
  huge.partName = "Resistor 10k 0603";
  huge.notes.reserve(1024U * 1024U);
  while (huge.notes.size() < 1024U * 1024U) huge.notes += "10k ";
  huge.quantity = 5;
  InventoryItem bigger;
  bigger.id = "bigger";
  bigger.partName = "Resistor 10k 0603";
  bigger.quantity = 500;
  const vector<InventoryItem> items = {huge, bigger};
  BomLine line;
  line.designators = {"R1"};
  line.footprint = "R_0603_1608Metric";
  line.designation = "10k";
  line.quantityPerBoard = 1;
  KicadBomFile bom;
  bom.ok = true;
  bom.lines.assign(300, line);
  const auto analysis = analyzeBom(bom, items, 1, {});
  assert(analysis.matches.size() == 300);
  // Equal scores are ordered by stock, so the bigger reel comes first.
  assert(!analysis.matches.front().candidates.empty());
  assert(analysis.matches.front().candidates.front().itemId == "bigger");
}

void testMatchingPrefersValueAndPackage() {
  vector<InventoryItem> items;

  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 50V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 340;
  cap.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0603 (1608 Metric)"}};
  items.push_back(cap);

  InventoryItem wrongPackage = cap;
  wrongPackage.id = "cap-100nf-0805";
  wrongPackage.partName = "CAP CER 100NF 50V X7R 0805";
  wrongPackage.quantity = 9000;
  wrongPackage.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0805 (2012 Metric)"}};
  items.push_back(wrongPackage);

  InventoryItem noPackage = cap;
  noPackage.id = "cap-100nf-unknown";
  noPackage.partName = "Bulk 100nF";
  noPackage.quantity = 5;
  noPackage.parameters = {{"Capacitance", "100 nF"}};
  items.push_back(noPackage);

  InventoryItem module;
  module.id = "esp32-module";
  module.partName = "IC RF TXRX+MCU MODULE";
  module.category = "Integrated Circuits";
  module.quantity = 7;
  module.sku = "ESP32-S3-WROOM-1-N16R8";
  items.push_back(module);

  InventoryItem exactModule;
  exactModule.id = "esp32-exact";
  exactModule.partName = "Espressif module";
  exactModule.category = "Integrated Circuits";
  exactModule.quantity = 1;
  exactModule.sku = "ESP32-S3-WROOM-1";
  items.push_back(exactModule);

  const auto bom = parseKicadBomText(kicadBom, "Astro Arrow");
  auto analysis = analyzeBom(bom, items, 1, {});
  assert(analysis.lines.size() == analysis.matches.size());

  const auto lineIndexOf = [&](const string& designation) {
    for (size_t index = 0; index < analysis.lines.size(); ++index) {
      if (analysis.lines[index].designation == designation) return index;
    }
    assert(false);
    return size_t{0};
  };

  // Value plus package ranks the 0603 part first; the package-less part also fits, so confirm.
  const auto capIndex = lineIndexOf("100nF");
  assert(analysis.matches[capIndex].chosenItemId() == "cap-100nf-0603");
  assert(analysis.matches[capIndex].needed == 2);
  assert(analysis.matches[capIndex].available == 340);
  assert(!analysis.matches[capIndex].confirmed);
  assert(!analysis.matches[capIndex].sufficient);
  assert(analysis.matches[capIndex].check == BomCheckReason::Ambiguous);
  // The 0805 part is rejected outright; only the 0603 and the package-less
  // fallback are offered as alternates.
  assert(analysis.matches[capIndex].candidates.size() == 2);

  // An exact SKU match outranks a substring hit on a bigger reel.
  const auto moduleIndex = lineIndexOf("ESP32-S3-WROOM-1");
  assert(analysis.matches[moduleIndex].chosenItemId() == "esp32-exact");

  // Nothing in stock is a 100uF radial, so that line is a shortage.
  const auto radialIndex = lineIndexOf("100uF");
  assert(analysis.matches[radialIndex].candidates.empty());
  assert(!analysis.matches[radialIndex].sufficient);
  assert(analysis.shortCount == 5);  // five of the seven orderable lines are not covered by this stock
  assert(analysis.confirmCount == 1);  // the 100nF line waits for the user to pick its part
  assert(analysis.readyCount == 1);    // only the exact module match is authorised on identity alone
  assert(!bomBuildReady(analysis));

  // A line needing more than the shelf holds is short.
  const auto oneMicroIndex = lineIndexOf("1uF");
  assert(!analysis.matches[oneMicroIndex].sufficient);

  // A confirmation pins the chosen part across re-analysis, while that part is unchanged.
  const auto& noPackageItem = items[2];
  map<string, string> confirmations;
  confirmations[bomLineKey(analysis.lines[capIndex])] =
      encodeBomConfirmation({noPackageItem.id, bomItemFingerprint(noPackageItem)});
  const auto pinned = analyzeBom(bom, items, 1, confirmations);
  assert(pinned.matches[capIndex].chosenItemId() == "cap-100nf-unknown");
  assert(pinned.matches[capIndex].confirmed);
  assert(pinned.matches[capIndex].sufficient);
  assert(pinned.matches[capIndex].check == BomCheckReason::None);

  // A bare item id from earlier versions is not a confirmation.
  map<string, string> bareId;
  bareId[bomLineKey(analysis.lines[capIndex])] = "cap-100nf-unknown";
  const auto unpinned = analyzeBom(bom, items, 1, bareId);
  assert(!unpinned.matches[capIndex].confirmed);
  assert(unpinned.matches[capIndex].check == BomCheckReason::OverrideLost);
  assert(unpinned.matches[capIndex].chosenItemId() == "cap-100nf-0603");

  // A confirmation whose item has changed is lost. Nothing is put in its place silently.
  InventoryItem changedItem = noPackageItem;
  changedItem.partName = "Bulk 100nF, different reel";
  vector<InventoryItem> changedItems = items;
  changedItems[2] = changedItem;
  const auto stale = analyzeBom(bom, changedItems, 1, confirmations);
  assert(!stale.matches[capIndex].confirmed);
  assert(stale.matches[capIndex].check == BomCheckReason::OverrideLost);
  assert(stale.matches[capIndex].chosenItemId() == "cap-100nf-0603");

  // Board count scales every requirement and can flip a line into shortage.
  const auto doubled = analyzeBom(bom, items, 2, {});
  assert(doubled.boards == 2);
  for (size_t index = 0; index < doubled.matches.size(); ++index) {
    assert(doubled.matches[index].needed == analysis.matches[index].needed * 2);
  }
  const auto exactIndex = lineIndexOf("ESP32-S3-WROOM-1");
  assert(analysis.matches[exactIndex].sufficient);   // 1 needed, 1 in stock
  assert(!doubled.matches[exactIndex].sufficient);   // 2 needed, 1 in stock
  assert(bomBuildReady(analysis) == (analysis.shortCount == 0 && analysis.confirmCount == 0 && !analysis.matches.empty()));
}

// Builds a hand-made analysis so the pick route is tested independently of the matcher.
BomAnalysis pickPlanAnalysis(const vector<tuple<string, string, int, vector<string>>>& lines) {
  BomAnalysis analysis;
  for (const auto& [designation, itemId, needed, designators] : lines) {
    BomLine line;
    line.designation = designation;
    line.footprint = "C_0603_1608Metric";
    line.designators = designators;
    line.quantityPerBoard = needed;
    BomMatch match;
    match.lineIndex = analysis.lines.size();
    if (!itemId.empty()) match.candidates.push_back({itemId, 100});
    // The pick walkthrough only uses confirmed matches, so model confirmed lines.
    match.confirmed = !itemId.empty();
    match.needed = needed;
    analysis.lines.push_back(line);
    analysis.matches.push_back(match);
  }
  return analysis;
}

void testBomIdentityMatching() {
  InventoryItem plain;
  plain.id = "cap-100n-plain";
  plain.partName = "CAP CER 100NF 16V X7R 0402";
  plain.quantity = 100;
  plain.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem withMpn = plain;
  withMpn.id = "cap-100n-mpn";
  withMpn.sku = "CL05B104KO5NNNC";
  withMpn.quantity = 50;

  // The manufacturer part number identifies one item, so that item is accepted on identity alone.
  const auto mpnLine = bomTestLine("100nF", "C0402", 4, "", "", "CL05B104KO5NNNC");
  const auto identified = analyzeBom(bomTestFile({mpnLine}), {plain, withMpn}, 1, {}).matches.front();
  assert(identified.confirmed);
  assert(identified.check == BomCheckReason::None);
  assert(identified.chosenItemId() == "cap-100n-mpn");
  assert(identified.sufficient);

  // The named part is not in stock, so the user decides, even though the value fits.
  const auto notInStock = analyzeBom(bomTestFile({mpnLine}), {plain}, 1, {}).matches.front();
  assert(!notInStock.confirmed);
  assert(!notInStock.sufficient);
  assert(notInStock.check == BomCheckReason::IdentityNotInStock);
  assert(notInStock.needsConfirmation());

  // An LCSC number the stock cannot identify never matches on value alone.
  const auto lcscLine = bomTestLine("100nF", "C0402", 4, "LCSC", "C60474");
  const auto lcsc = analyzeBom(bomTestFile({lcscLine}), {plain}, 1, {}).matches.front();
  assert(!lcsc.confirmed);
  assert(lcsc.check == BomCheckReason::IdentityNotInStock);

  // A DigiKey part number identifies its item, even when another item fits by value.
  InventoryItem digiKeyResistor;
  digiKeyResistor.id = "res-dk";
  digiKeyResistor.partName = "RES 10K 1% 0402";
  digiKeyResistor.digikeyPartNumber = "311-10.0KLRCT-ND";
  digiKeyResistor.quantity = 20;
  digiKeyResistor.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem otherResistor = digiKeyResistor;
  otherResistor.id = "res-other";
  otherResistor.digikeyPartNumber = "311-OTHER-ND";
  const auto dkLine = bomTestLine("10k", "R0402", 1, "DigiKey", "311-10.0KLRCT-ND");
  const auto dk = analyzeBom(bomTestFile({dkLine}), {otherResistor, digiKeyResistor}, 1, {}).matches.front();
  assert(dk.confirmed);
  assert(dk.chosenItemId() == "res-dk");

  // Part numbers match whole words: LM3585 is not LM358.
  InventoryItem lm3585 = plain;
  lm3585.id = "opamp-lm3585";
  lm3585.partName = "LM3585 OPAMP SOIC-8";
  lm3585.parameters.clear();
  InventoryItem lm358 = lm3585;
  lm358.id = "opamp-lm358";
  lm358.partName = "LM358 OPAMP SOIC-8";
  const auto opampLine = bomTestLine("LM358", "SOIC-8", 1);
  const auto opamp = analyzeBom(bomTestFile({opampLine}), {lm3585}, 1, {}).matches.front();
  assert(opamp.candidates.empty());
  assert(!opamp.confirmed);
  const auto opampFound = analyzeBom(bomTestFile({opampLine}), {lm3585, lm358}, 1, {}).matches.front();
  assert(opampFound.confirmed);
  assert(opampFound.chosenItemId() == "opamp-lm358");
  assert(opampFound.candidates.size() == 1);
  assert(opampFound.candidates.front().identity);

  // Two equally good parts and no identifier: the user decides; the best is only suggested.
  InventoryItem tight = otherResistor;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  tight.digikeyPartNumber.clear();
  tight.quantity = 500;
  InventoryItem loose = otherResistor;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.digikeyPartNumber.clear();
  loose.quantity = 0;
  const auto ambiguous = analyzeBom(bomTestFile({bomTestLine("10k", "R0402", 1)}), {loose, tight}, 1, {}).matches.front();
  assert(!ambiguous.confirmed);
  assert(!ambiguous.sufficient);
  assert(ambiguous.check == BomCheckReason::Ambiguous);
  assert(ambiguous.chosenItemId() == "res-01pct");  // the suggestion is the larger reel, never the authority

  // A part with a matching value but no package on either side is offered, not accepted.
  InventoryItem noPackage = plain;
  noPackage.id = "cap-no-package";
  noPackage.partName = "CAP CER 100NF 16V X7R";
  noPackage.parameters = {{"Capacitance", "100 nF"}};
  const auto unverified = analyzeBom(bomTestFile({bomTestLine("100nF", "C0402", 4)}), {noPackage}, 1, {}).matches.front();
  assert(!unverified.confirmed);
  assert(unverified.check == BomCheckReason::Unverified);
  assert(analyzeBom(bomTestFile({bomTestLine("100nF", "C0402", 4)}), {plain}, 1, {}).matches.front().confirmed);

  // A quantity that disagrees with the designators waits for the user, even with one part in stock.
  auto conflicted = bomTestLine("10k", "R0402", 3);
  conflicted.quantityConflict = true;
  const auto conflict = analyzeBom(bomTestFile({conflicted}), {loose}, 1, {}).matches.front();
  assert(!conflict.confirmed);
  assert(conflict.check == BomCheckReason::QuantityConflict);
}

// Shops sell the 1N4148W of a parts list as 1N4148W-7-F. It is offered, and never taken by itself.
void testANumberWithAnotherEndingIsOffered() {
  InventoryItem diode;
  diode.id = "diode";
  diode.partName = "DIODE GEN PURP 100V 300MA SOD123";
  diode.sku = "1N4148W-7-F";
  diode.quantity = 25;
  const auto match = [](const string& number, const string& footprint, const InventoryItem& item) {
    return analyzeBom(bomTestFile({bomTestLine(number, footprint, 2)}), {item}, 1, {}).matches.front();
  };
  const auto offered = match("1N4148W", "D_SOD-123", diode);
  assert(offered.candidates.size() == 1);
  assert(!offered.confirmed);
  assert(offered.needsConfirmation());
  assert(offered.check == BomCheckReason::SimilarNumber);

  // The other way round, for a part that was typed in by hand.
  InventoryItem typed;
  typed.id = "typed";
  typed.partName = "1N4148W";
  typed.quantity = 25;
  assert(match("1N4148W-7-F", "D_SOD-123", typed).needsConfirmation());

  auto glass = diode;
  glass.parameters = {{"Package", "DO-35"}};
  assert(match("1N4148W", "D_SOD-123", glass).candidates.empty());
  auto amplifier = diode;
  amplifier.sku = "LM3580";
  assert(match("LM358", "", amplifier).candidates.empty());
  amplifier.sku = "LM358DR";
  assert(match("LM358", "", amplifier).needsConfirmation());
  amplifier.sku = "BC547";
  assert(match("BC54", "", amplifier).candidates.empty());  // too short to mean anything

  // The right number still wins without a question.
  auto exact = diode;
  exact.id = "exact";
  exact.sku = "1N4148W";
  const auto both = analyzeBom(bomTestFile({bomTestLine("1N4148W", "D_SOD-123", 2)}), {diode, exact}, 1, {}).matches.front();
  assert(both.confirmed);
  assert(both.chosenItemId() == "exact");
}

// The parts list wants RC0603FR-0710K. The same resistor on another reel is nearer than a 10k of another maker.
void testASimilarNumberComesBeforeAnotherMaker() {
  InventoryItem other;
  other.id = "other";
  other.partName = "RES 10K OHM 1% 1/10W 0603";
  other.sku = "ERJ-3EKF1002V";
  other.category = "Resistors";
  other.quantity = 500;
  other.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0603"}};
  auto reel = other;
  reel.id = "reel";
  reel.sku = "RC0603FR-0710KL";
  reel.quantity = 5;
  auto line = bomTestLine("10k", "R_0603_1608Metric", 2);
  line.manufacturerPartNumber = "RC0603FR-0710K";
  const auto match = analyzeBom(bomTestFile({line}), {other, reel}, 1, {}).matches.front();
  assert(match.candidates.size() == 2);
  assert(match.candidates.front().itemId == "reel");
  assert(match.check == BomCheckReason::SimilarNumber);
}

// A 5 W resistor and a 1/8 W one are both "axial". The value fits, and the user has a look at the size.
void testAThroughHolePackageAloneIsNotEnough() {
  InventoryItem small;
  small.id = "small";
  small.partName = "RES 10K OHM 1/8W AXIAL";
  small.category = "Resistors";
  small.quantity = 100;
  small.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "Axial"}};
  const auto match = analyzeBom(bomTestFile({bomTestLine("10k", "R_Axial_DIN0411_L9.9mm_D3.6mm_P12.70mm_Horizontal", 1)}),
                                {small}, 1, {}).matches.front();
  assert(match.candidates.size() == 1);
  assert(!match.confirmed);
  assert(match.check == BomCheckReason::Unverified);

  // MELF comes in three sizes.
  small.partName = "RES 10K OHM 1% 1W MELF";
  small.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "MELF"}};
  const auto melf = analyzeBom(bomTestFile({bomTestLine("10k", "R_MELF", 1)}), {small}, 1, {}).matches.front();
  assert(melf.candidates.size() == 1);
  assert(!melf.confirmed);
}

void testBomNearValueNeedsConfirmation() {
  const auto resistor = [](const string& id, const string& value, const string& package) {
    InventoryItem item;
    item.id = id;
    item.partName = "Resistor";
    item.quantity = 100;
    item.parameters = {{"Resistance", value}};
    if (!package.empty()) item.parameters.push_back({"Package / Case", package});
    return item;
  };
  const auto match = [](const string& value, const vector<InventoryItem>& items) {
    return analyzeBom(bomTestFile({bomTestLine(value, "R0402", 1)}), items, 1, {}).matches.front();
  };
  const auto exact = resistor("12k", "12 kOhms", "0402 (1005 Metric)");
  const auto near = resistor("12k1", "12.1 kOhms", "0402 (1005 Metric)");

  // 12.1k is within 1% of 12k. It is offered with its difference and waits for the user.
  const auto offered = match("12k", {near});
  assert(!offered.confirmed);
  assert(!offered.sufficient);
  assert(offered.check == BomCheckReason::NearValue);
  assert(offered.candidates.size() == 1U);
  assert(fabs(offered.candidates.front().valueDifference - 0.1 / 12.0) < 1e-9);
  assert(match("12.1k", {exact}).candidates.front().valueDifference < 0.0);

  // The right value is still taken on its own, whichever is listed first and however large the other reel is.
  auto plenty = near;
  plenty.quantity = 5000;
  for (const auto& items : {vector<InventoryItem>{exact, plenty}, vector<InventoryItem>{plenty, exact}}) {
    const auto chosen = match("12k", items);
    assert(chosen.confirmed);
    assert(chosen.chosenItemId() == "12k");
    assert(chosen.candidates.size() == 2U);
  }
  // Different spellings of one value are the same value.
  for (const auto* spelling : {"12000", "12k", "12K0", "12 kOhm", "0.012M"}) assert(match(spelling, {exact}).confirmed);

  // The right value in an unknown package does not win over a near one in the right package, or the reverse.
  const auto unknownPackage = resistor("12k-loose", "12 kOhms", "");
  const auto unclear = match("12k", {near, unknownPackage});
  assert(!unclear.confirmed);
  assert(unclear.check == BomCheckReason::Unverified);
  assert(unclear.chosenItemId() == "12k-loose");
  assert(match("12k", {resistor("12k1-loose", "12.1 kOhms", "")}).check == BomCheckReason::NearValue);
  // Another package, another unit and a value beyond 1% are not offered at all.
  assert(match("12k", {resistor("12k1-0805", "12.1 kOhms", "0805 (2012 Metric)")}).candidates.empty());
  assert(match("12uF", {near}).candidates.empty());
  assert(match("12k", {resistor("12k4", "12.4 kOhms", "0402 (1005 Metric)")}).candidates.empty());

  // A confirmed near part stays confirmed.
  const auto line = bomTestLine("12k", "R0402", 1);
  const map<string, string> confirmations{{bomLineKey(line), encodeBomConfirmation({"12k1", bomItemFingerprint(near)})}};
  assert(analyzeBom(bomTestFile({line}), {near}, 1, confirmations).matches.front().sufficient);
}

void testBomLcscPartNumberMatching() {
  InventoryItem plain;
  plain.id = "cap-100n-plain";
  plain.partName = "CAP CER 100NF 16V X7R 0402";
  plain.quantity = 100;
  plain.parameters = {{"Capacitance", "100 nF"}, {"Package / Case", "0402 (1005 Metric)"}};

  InventoryItem lcscItem = plain;
  lcscItem.id = "cap-100n-lcsc";
  lcscItem.sku = "C60474";
  lcscItem.quantity = 50;

  InventoryItem differentSkuItem = plain;
  differentSkuItem.id = "cap-100n-diff";
  differentSkuItem.sku = "C99999";
  differentSkuItem.quantity = 50;

  // An LCSC line whose supplier part equals a stock sku is an identity match.
  const auto lcscLine = bomTestLine("100nF", "C0402", 4, "LCSC", "C60474");
  const auto matched = analyzeBom(bomTestFile({lcscLine}), {lcscItem}, 1, {}).matches.front();
  assert(matched.confirmed);
  assert(matched.check == BomCheckReason::None);
  assert(matched.chosenItemId() == "cap-100n-lcsc");
  assert(matched.sufficient);
  assert(matched.candidates.size() == 1);
  assert(matched.candidates.front().identity);
  assert(matched.candidates.front().score == 100);

  // Also matches when vendorMetadata.provider is LCSC and providerProductNumber matches.
  InventoryItem metaItem = plain;
  metaItem.id = "cap-100n-meta";
  metaItem.vendorMetadata.provider = "LCSC";
  metaItem.vendorMetadata.providerProductNumber = "C60474";
  const auto metaMatched = analyzeBom(bomTestFile({lcscLine}), {metaItem}, 1, {}).matches.front();
  assert(metaMatched.confirmed);
  assert(metaMatched.chosenItemId() == "cap-100n-meta");

  // A different SKU does not match, and the line is not confirmed on value alone.
  const auto unmatched = analyzeBom(bomTestFile({lcscLine}), {differentSkuItem}, 1, {}).matches.front();
  assert(!unmatched.confirmed);
  assert(unmatched.check == BomCheckReason::IdentityNotInStock);

  // A DigiKey-supplier line does NOT match via sku.
  InventoryItem dkSkuItem = plain;
  dkSkuItem.id = "cap-dk-sku";
  dkSkuItem.sku = "1276-1000-1-ND";
  const auto dkLine = bomTestLine("100nF", "C0402", 4, "DigiKey", "1276-1000-1-ND");
  const auto dkResult = analyzeBom(bomTestFile({dkLine}), {dkSkuItem}, 1, {}).matches.front();
  assert(!dkResult.confirmed);
  assert(dkResult.check == BomCheckReason::IdentityNotInStock);
}

void testBomConfirmationLifecycle() {
  InventoryItem loose;
  loose.id = "res-1pct";
  loose.partName = "RES 10K 1% 0402";
  loose.quantity = 0;
  loose.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  InventoryItem tight = loose;
  tight.id = "res-01pct";
  tight.partName = "RES 10K 0.1% 0402";
  tight.quantity = 500;
  const vector<InventoryItem> items = {loose, tight};
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 1)});
  const auto key = bomLineKey(bom.lines.front());

  // Confirming the 1% part pins it, even though the 0.1% reel ranks first.
  map<string, string> confirmations = {{key, encodeBomConfirmation({loose.id, bomItemFingerprint(loose)})}};
  const auto confirmed = analyzeBom(bom, items, 1, confirmations).matches.front();
  assert(confirmed.confirmed);
  assert(confirmed.chosenItemId() == "res-1pct");

  // Stock moving does not invalidate a confirmation: quantity is not part of the fingerprint.
  auto moved = items;
  moved[0].quantity = 3;
  assert(analyzeBom(bom, moved, 1, confirmations).matches.front().confirmed);

  // Changing what the matcher reads invalidates it; nothing is swapped in silently.
  auto edited = items;
  edited[0].partName = "RES 10K 1% 0402 reel replaced";
  const auto lost = analyzeBom(bom, edited, 1, confirmations).matches.front();
  assert(!lost.confirmed);
  assert(lost.check == BomCheckReason::OverrideLost);
  assert(lost.chosenItemId() == "res-01pct");

  // A confirmation for an item that has gone is lost the same way.
  const auto gone = analyzeBom(bom, {tight}, 1, confirmations).matches.front();
  assert(!gone.confirmed);
  assert(gone.check == BomCheckReason::OverrideLost);

  // "Next match" moves the suggestion but never confirms it.
  const auto suggested = analyzeBom(bom, items, 1, {}, {{key, loose.id}}).matches.front();
  assert(!suggested.confirmed);
  assert(suggested.chosenItemId() == "res-1pct");
  assert(suggested.check == BomCheckReason::Ambiguous);

  // A bare item id from earlier versions is not a confirmation.
  const auto bare =analyzeBom(bom, items, 1, {{key, loose.id}}).matches.front();
  assert(!bare.confirmed);
  assert(bare.check == BomCheckReason::OverrideLost);

  // Only a complete, well-formed confirmation decodes.
  assert(!decodeBomConfirmation("").has_value());
  assert(!decodeBomConfirmation("res-1pct").has_value());
  assert(!decodeBomConfirmation("res-1pct\x1e").has_value());
  assert(!decodeBomConfirmation("res-1pct\x1e" "xyz").has_value());
  assert(!decodeBomConfirmation("\x1e" "0123456789abcdef").has_value());
  const auto decoded = decodeBomConfirmation("res-1pct\x1e" "0123456789abcdef");
  assert(decoded.has_value());
  assert(decoded->itemId == "res-1pct");
  assert(decoded->fingerprint == "0123456789abcdef");

  // Fingerprints are stable: the same item always gives the same text, and an edit changes it.
  assert(bomItemFingerprint(loose) == bomItemFingerprint(loose));
  assert(bomItemFingerprint(loose) != bomItemFingerprint(edited.front()));
  assert(bomItemFingerprint(loose).size() == 16);
  // A TME record kept beside the source is matched, so changing it invalidates the confirmation.
  auto withTme = loose;
  VendorProductMetadata tmeRecord;
  tmeRecord.provider = "tme";
  tmeRecord.providerProductNumber = "LM358D";
  withTme.vendorSources.push_back(tmeRecord);
  auto changedTme = withTme;
  changedTme.vendorSources.front().providerProductNumber = "LM358DT";
  assert(bomItemFingerprint(withTme) != bomItemFingerprint(loose));
  assert(bomItemFingerprint(withTme) != bomItemFingerprint(changedTme));
}

void testBomPickPlanRoute() {
  InventoryStore store;
  InventatoryRack rack1{"rack-1", "R1", "Capacitors", 5, 5, 0};
  InventatoryRack rack4{"rack-4", "R4", "Resistors", 5, 5, 0};
  store.racks() = {rack4, rack1};  // stored out of order on purpose
  const auto addItem = [&](const string& id, int quantity, const string& rackId, const string& slot, const string& location) {
    InventoryItem item;
    item.id = id;
    item.partName = id;
    item.quantity = quantity;
    item.rackId = rackId;
    item.rackSlot = slot;
    item.location = location;
    store.items().push_back(item);
  };
  addItem("cap-100n", 41, "rack-1", "E3", "");
  addItem("cap-1u", 7, "rack-1", "C5", "");
  addItem("cap-10n", 3, "rack-1", "E2", "");  // short: 4 needed, 3 on hand
  addItem("res-1k", 84, "rack-4", "D4", "");
  addItem("switch", 5, "", "", "Drawer 2");
  addItem("empty", 0, "rack-1", "A1", "");    // matched but nothing on hand

  auto analysis = pickPlanAnalysis({
      {"100nF", "cap-100n", 10, {"C1", "C2"}},
      {"1uF", "cap-1u", 6, {"C4"}},
      {"10nF", "cap-10n", 4, {"C20"}},
      {"1K", "res-1k", 6, {"R1"}},
      {"RST", "switch", 2, {"SW1", "SW2"}},
      {"ESP32", "", 1, {"U1"}},       // no stock at all
      {"22uF", "empty", 3, {"C17"}},  // matched, but the shelf is empty
  });
  recomputeBomTotals(analysis, store.items());

  const auto plan = planBomPicks(analysis, store);
  // Racks in rack order, then the loose stop. Lines with nothing on hand never become picks.
  assert(plan.stops.size() == 3);
  assert(plan.stops[0].title == "Rack 1");
  assert(plan.stops[0].rackId == "rack-1");
  assert(plan.stops[1].title == "Rack 4");
  assert(plan.stops[2].rackId.empty());
  assert(plan.stops[2].title == "Outside racks");
  assert(plan.stops[2].picks.front().slot == "Drawer 2");
  assert(plan.pickLines == 5);
  for (const auto& stop : plan.stops) {
    for (const auto& pick : stop.picks) assert(pick.designation != "ESP32" && pick.designation != "22uF");
  }

  // Rack 1 is sorted by slot, and the short line takes what the shelf has.
  const auto& rack = plan.stops[0];
  assert(rack.picks.size() == 3);
  assert(rack.picks[0].slot == "C5");
  assert(rack.picks[1].slot == "E2");
  assert(rack.picks[2].slot == "E3");
  assert(rack.picks[1].needed == 4);
  assert(rack.picks[1].quantity == 3);
  assert(rack.pieces() == 6 + 3 + 10);
  assert(plan.pieces == 19 + 6 + 2);

  // Every line that is not fully covered is on the shopping list, including the partly covered one.
  assert(plan.shortMatches.size() == 3);

  // The guiding sentences read as plain text.
  assert(voiceText(bomPickStopTitle(rack)) == "Rack 1: take 19 pieces from 3 slots");
  assert(voiceText(bomPickStopTitle(plan.stops[2])) == "Collect 2 pieces kept outside racks");
  assert(voiceText(bomPickNextStop(plan, 0)) == "Then Rack 4: 6 pieces from 1 slot.");
  assert(voiceText(bomPickNextStop(plan, 1)) == "Then 2 pieces kept outside racks.");
  assert(voiceText(bomPickNextStop(plan, 2)) == "This is the last stop.");

  // Finish lines.
  assert(voiceText(bomPickFinishTitle(27, 27)) == "All 27 pieces are picked");
  assert(voiceText(bomPickFinishTitle(25, 27)) == "25 of 27 pieces are picked");
  assert(voiceText(bomPickFinishGuide({"1uF", "10nF"}, 3)) ==
         "Deducting leaves 1uF and 10nF low. 3 lines are still on the shopping list.");
  assert(voiceText(bomPickFinishGuide({}, 0)) == "Nothing runs low after deducting.");
  assert(voiceText(bomPickFinishGuide({"a", "b", "c", "d"}, 1)) ==
         "Deducting leaves 4 parts low. 1 line is still on the shopping list.");

  // Two lines drawing on the same item share what is on the shelf.
  auto shared = pickPlanAnalysis({{"100nF", "cap-100n", 30, {"C1"}}, {"0.1uF", "cap-100n", 30, {"C2"}}});
  recomputeBomTotals(shared, store.items());
  const auto sharedPlan = planBomPicks(shared, store);
  assert(sharedPlan.pieces == 41);
  assert(sharedPlan.stops.front().picks.size() == 2);

  // An analysis with no stock at all has no route.
  auto bare = pickPlanAnalysis({{"ESP32", "", 1, {"U1"}}});
  recomputeBomTotals(bare, store.items());
  assert(planBomPicks(bare, store).empty());
}

void testMatchingIgnoresPackageCodesAndPinCounts() {
  // Package codes and pin counts inside part names are not component values.
  vector<InventoryItem> items;
  InventoryItem cap;
  cap.id = "cap-100nf-0603";
  cap.partName = "CAP CER 100NF 16V X7R 0603";
  cap.category = "Capacitors";
  cap.quantity = 500;
  items.push_back(cap);

  InventoryItem header;
  header.id = "header-10";
  header.partName = "CONN HEADER 10 POS 2.54MM";
  header.category = "Connectors";
  header.quantity = 50;
  items.push_back(header);

  InventoryItem standoff;
  standoff.id = "standoff-m3";
  standoff.partName = "M3 STANDOFF 10MM";
  standoff.category = "Hardware";
  standoff.quantity = 20;
  items.push_back(standoff);

  InventoryItem resistor;
  resistor.id = "res-604-0603";
  resistor.partName = "RES 604 OHM 1% 0603";
  resistor.category = "Resistors";
  resistor.quantity = 100;
  items.push_back(resistor);

  KicadBomFile bom;
  bom.ok = true;
  const auto addLine = [&](const string& designation, const string& footprint) {
    BomLine line;
    line.designation = designation;
    line.footprint = footprint;
    line.designators = {"X1"};
    line.quantityPerBoard = 1;
    bom.lines.push_back(line);
  };
  addLine("604", "R_0603_1608Metric");
  addLine("10", "");
  addLine("300k", "R_0603_1608Metric");
  addLine("4R7", "R_0603_1608Metric");

  const auto analysis = analyzeBom(bom, items, 1, {});
  // The capacitor's 0603 must not become a 603 ohm candidate for a 604 ohm line.
  assert(analysis.matches[0].candidates.size() == 1);
  assert(analysis.matches[0].chosenItemId() == "res-604-0603");
  // "10 POS" is a pin count, so the 10 ohm line has no candidate.
  assert(analysis.matches[1].candidates.empty());
  assert(analysis.matches[2].candidates.empty());
  assert(analysis.matches[3].candidates.empty());
}

// A Mouser part number matches the stock part that carries it, never a same-text DigiKey part.
void testBomMouserLineMatching() {
  InventoryItem mouserItem;
  mouserItem.id = "opa-mouser";
  mouserItem.partName = "Synthetic dual amplifier";
  mouserItem.quantity = 10;
  mouserItem.vendorMetadata.provider = kVendorProviderMouser;
  mouserItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";
  InventoryItem digiKeyItem;
  digiKeyItem.id = "opa-digikey";
  digiKeyItem.partName = "Synthetic dual amplifier";
  digiKeyItem.quantity = 10;
  digiKeyItem.digikeyPartNumber = "999-SYN-OPA-0001";
  digiKeyItem.vendorMetadata.provider = kVendorProviderDigiKey;
  digiKeyItem.vendorMetadata.providerProductNumber = "999-SYN-OPA-0001";

  const auto mouserLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "Mouser", "999-SYN-OPA-0001");
  const auto matched = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem, mouserItem}, 1, {}).matches.front();
  assert(matched.confirmed);
  assert(matched.chosenItemId() == "opa-mouser");
  assert(matched.candidates.size() == 1);
  assert(matched.candidates.front().identity);

  // The DigiKey part alone is not the part the line names.
  const auto digiKeyOnly = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem}, 1, {}).matches.front();
  assert(digiKeyOnly.candidates.empty());
  assert(!digiKeyOnly.confirmed);

  // A DigiKey line with the same text matches the DigiKey part, never the Mouser part.
  const auto digiKeyLine = bomTestLine("Dual amplifier", "SOIC-8_3.9x4.9mm_P1.27mm", 1, "DigiKey", "999-SYN-OPA-0001");
  const auto digiKeyMatch = analyzeBom(bomTestFile({digiKeyLine}), {mouserItem, digiKeyItem}, 1, {}).matches.front();
  assert(digiKeyMatch.confirmed);
  assert(digiKeyMatch.chosenItemId() == "opa-digikey");
  assert(digiKeyMatch.candidates.size() == 1);
  assert(analyzeBom(bomTestFile({digiKeyLine}), {mouserItem}, 1, {}).matches.front().candidates.empty());

  // A Mouser record kept beside a DigiKey source counts as well, as a TME record does.
  InventoryItem beside;
  beside.id = "opa-beside";
  beside.partName = "Synthetic dual amplifier";
  beside.quantity = 4;
  beside.digikeyPartNumber = "SYN-OPA-0001-ND";
  beside.vendorMetadata.provider = kVendorProviderDigiKey;
  beside.vendorMetadata.providerProductNumber = "SYN-OPA-0001-ND";
  VendorProductMetadata mouserRecord;
  mouserRecord.provider = kVendorProviderMouser;
  mouserRecord.providerProductNumber = "999-SYN-OPA-0001";
  beside.vendorSources = {mouserRecord};
  const auto besideMatch = analyzeBom(bomTestFile({mouserLine}), {digiKeyItem, beside}, 1, {}).matches.front();
  assert(besideMatch.confirmed);
  assert(besideMatch.chosenItemId() == "opa-beside");
}

// A 10k resistor in 0402 that a "10k R0402" line accepts without asking.
InventoryItem plainResistor(const string& id, int quantity) {
  InventoryItem item;
  item.id = id;
  item.partName = "RES 10K 0402";
  item.quantity = quantity;
  item.parameters = {{"Resistance", "10 kOhms"}, {"Package / Case", "0402 (1005 Metric)"}};
  return item;
}

// Ten in stock, twelve needed: two are missing, and only two.
void testLinesThatShareAPartNeedStockForBoth() {
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 6), bomTestLine("10k", "R0402", 6)});
  const auto short2 = analyzeBom(bom, {plainResistor("res", 10)}, 1, {});
  assert(short2.matches[0].confirmed);
  assert(short2.matches[1].confirmed);
  assert(short2.readyCount == 1);
  assert(bomQuantityToBuy(short2.matches[0]) + bomQuantityToBuy(short2.matches[1]) == 2U);

  const auto enoughForBoth = analyzeBom(bom, {plainResistor("res", 12)}, 1, {});
  assert(enoughForBoth.readyCount == 2);
}

void testTwoPartsWithThePartNumberOfTheLineAreAskedAbout() {
  auto first = plainResistor("reel-a", 10);
  auto second = plainResistor("reel-b", 10);
  first.vendorMetadata.manufacturerPartNumber = second.vendorMetadata.manufacturerPartNumber = "RC0402FR-0710KL";
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 1, "", "", "RC0402FR-0710KL")});
  const auto match = analyzeBom(bom, {first, second}, 1, {}).matches.front();
  assert(!match.confirmed);
  assert(match.check == BomCheckReason::Ambiguous);
  assert(analyzeBom(bom, {first}, 1, {}).matches.front().confirmed);
}

// The user chose a 50 V part. It is edited to 6 V, so the choice was made for another part.
void testAConfirmationEndsWhenAParameterChanges() {
  auto chosen = plainResistor("chosen", 10);
  chosen.parameters.push_back({"Voltage", "50 V"});
  const auto bom = bomTestFile({bomTestLine("10k", "R0402", 1)});
  const map<string, string> confirmations = {
      {bomLineKey(bom.lines.front()), encodeBomConfirmation({chosen.id, bomItemFingerprint(chosen)})}};
  const vector<InventoryItem> before = {chosen, plainResistor("other", 10)};
  assert(analyzeBom(bom, before, 1, confirmations).matches.front().confirmed);

  auto after = before;
  after.front().parameters.back().value = "6 V";
  const auto match = analyzeBom(bom, after, 1, confirmations).matches.front();
  assert(!match.confirmed);
  assert(match.check == BomCheckReason::OverrideLost);
}

}  // namespace

void inventatory_test::registerBomMatchingTests(TestList& tests) {
  tests.add("bom", "BomAnalysisHugeDescriptionAndTieBreak", testBomAnalysisHugeDescriptionAndTieBreak);
  tests.add("bom", "MatchingPrefersValueAndPackage", testMatchingPrefersValueAndPackage);
  tests.add("bom", "MatchingIgnoresPackageCodesAndPinCounts", testMatchingIgnoresPackageCodesAndPinCounts);
  tests.add("bom", "BomIdentityMatching", testBomIdentityMatching);
  tests.add("bom", "BomNearValueNeedsConfirmation", testBomNearValueNeedsConfirmation);
  tests.add("bom", "BomLcscPartNumberMatching", testBomLcscPartNumberMatching);
  tests.add("bom", "BomConfirmationLifecycle", testBomConfirmationLifecycle);
  tests.add("bom", "PickPlanRoute", testBomPickPlanRoute);
  tests.add("bom", "BomMouserLineMatching", testBomMouserLineMatching);
  tests.add("bom", "LinesThatShareAPartNeedStockForBoth", testLinesThatShareAPartNeedStockForBoth);
  tests.add("bom", "TwoPartsWithThePartNumberOfTheLineAreAskedAbout", testTwoPartsWithThePartNumberOfTheLineAreAskedAbout);
  tests.add("bom", "ANumberWithAnotherEndingIsOffered", testANumberWithAnotherEndingIsOffered);
  tests.add("bom", "AConfirmationEndsWhenAParameterChanges", testAConfirmationEndsWhenAParameterChanges);
  tests.add("bom", "ASimilarNumberComesBeforeAnotherMaker", testASimilarNumberComesBeforeAnotherMaker);
  tests.add("bom", "AThroughHolePackageAloneIsNotEnough", testAThroughHolePackageAloneIsNotEnough);
}
