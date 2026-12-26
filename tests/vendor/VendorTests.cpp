// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Offers, price breaks and request limits.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "core/bom/BomMatch.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "core/inventory/VendorProvider.h"
#include "core/storage/InventorySqlite.h"
#include "core/vendor/VendorOffer.h"
#include "core/vendor/VendorOfferStore.h"
#include "core/vendor/VendorPurchase.h"
#include "core/vendor/VendorRateLimits.h"
#include "import/kicad/KicadBom.h"
#include "platform/mouser/MouserApi.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testVendorRateLimitCountsAndWarns() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // Mouser: 1000 per day. Requests spread over the day never reach the per-minute limit.
  for (int i = 0; i < 799; ++i) limits.recordRequest(Vendor::Mouser, start + i * 60);
  assert(limits.takeNotices().empty());
  limits.recordRequest(Vendor::Mouser, start + 799 * 60);  // 80%
  auto notices = limits.takeNotices();
  assert(notices.size() == 1);
  assert(!notices[0].limitReached);
  assert(notices[0].text.find("800 of 1000") != string::npos);
  // One warning per crossing, not one per request.
  limits.recordRequest(Vendor::Mouser, start + 800 * 60);
  assert(limits.takeNotices().empty());
  const auto now = start + 801 * 60;
  const auto snapshot = limits.snapshot(Vendor::Mouser, now);
  assert(snapshot.availableAt == 0);
  assert(snapshot.windows.size() == 2);
  assert(snapshot.windows[1].used == 801);
  assert(snapshot.windows[1].warn);
  assert(!snapshot.windows[1].full);
  limits.reset();
}

void testVendorRateLimitFullWindowSaysWhenItEnds() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  for (int i = 0; i < 30; ++i) limits.recordRequest(Vendor::Mouser, start + i);
  // 30 calls inside a minute: wait until the oldest one is a minute old.
  assert(limits.waitSeconds(Vendor::Mouser, start + 30) == 30);
  assert(limits.waitSeconds(Vendor::Mouser, start + 59) == 1);
  assert(limits.waitSeconds(Vendor::Mouser, start + 60) == 0);
  const auto snapshot = limits.snapshot(Vendor::Mouser, start + 30);
  assert(snapshot.windows[0].full);
  assert(snapshot.availableAt == start + 60);
  const auto message = limits.limitMessage(Vendor::Mouser, start + 30);
  assert(message.rfind("Mouser request limit reached", 0) == 0);
  assert(message.find("(30 per minute)") != string::npos);
  assert(message.find("available again at") != string::npos);
  assert(mouserLimitReached(message));
  assert(isVendorLimitMessage(message));
  limits.reset();
  // With nothing known, the old wording stays.
  assert(limits.limitMessage(Vendor::Mouser, start) == "Mouser request limit reached; try again later");
}

void testVendorRateLimitServerAnswerBlocks() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // DigiKey says the daily limit is used up and gives the wait in seconds.
  limits.recordLimitReached(Vendor::DigiKey, start, 3 * 3600);
  assert(limits.waitSeconds(Vendor::DigiKey, start + 10) == 3 * 3600 - 10);
  auto notices = limits.takeNotices();
  assert(notices.size() == 1);
  assert(notices[0].limitReached);
  assert(notices[0].text.find("available again at") != string::npos);
  // The same block is announced once.
  limits.recordLimitReached(Vendor::DigiKey, start, 3 * 3600);
  assert(limits.takeNotices().empty());
  // A short burst limit is waited out, so it does not raise a message.
  limits.recordLimitReached(Vendor::Mouser, start, 5);
  assert(limits.waitSeconds(Vendor::Mouser, start) == 5);
  assert(limits.takeNotices().empty());
  // Other vendors are unaffected.
  assert(limits.waitSeconds(Vendor::Tme, start) == 0);
  limits.reset();
}

void testVendorRateLimitServerQuotaRaisesCount() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  // This copy sent 3 requests; DigiKey reports that 900 of 1000 are used (other apps share the key).
  for (int i = 0; i < 3; ++i) limits.recordRequest(Vendor::DigiKey, start + i);
  limits.recordServerQuota(Vendor::DigiKey, start + 3, 1000, 100);
  const auto snapshot = limits.snapshot(Vendor::DigiKey, start + 4);
  assert(snapshot.windows[1].used == 900);
  assert(snapshot.windows[1].warn);
  limits.reset();
}

void testVendorRateLimitWithoutPublishedLimit() {
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  const std::int64_t start = 1'800'000'000;
  for (int i = 0; i < 500; ++i) limits.recordRequest(Vendor::Tme, start + i);
  assert(limits.waitSeconds(Vendor::Tme, start + 500) == 0);
  const auto snapshot = limits.snapshot(Vendor::Tme, start + 500);
  assert(snapshot.windows.empty());
  assert(snapshot.requestsLastDay == 500);
  assert(VendorRateLimits::usageSummary(snapshot).find("500 requests") != string::npos);
  assert(limits.takeNotices().empty());
  // A 429 from TME still blocks and is reported.
  limits.recordLimitReached(Vendor::Tme, start + 500, std::nullopt);
  assert(limits.waitSeconds(Vendor::Tme, start + 500) == 60);
  limits.reset();
}

void testVendorRateLimitPersistence() {
  TestTempRoot root;
  const auto file = root.path() / "vendor-usage.conf";
  auto& limits = VendorRateLimits::instance();
  limits.reset();
  limits.setStoragePath(file);
  const auto now = static_cast<std::int64_t>(std::time(nullptr));
  limits.recordRequest(Vendor::Mouser, now - 100);
  limits.recordRequest(Vendor::Mouser, now - 50);
  limits.recordLimitReached(Vendor::DigiKey, now, 4 * 3600);
  assert(filesystem::exists(file));
  assert(limits.takeNotices().size() == 1);
  // A new session reads the counts and the block back; the block is not announced again.
  limits.setStoragePath(file);
  assert(limits.snapshot(Vendor::Mouser, now).windows[1].used == 2);
  assert(limits.waitSeconds(Vendor::DigiKey, now) > 3 * 3600);
  assert(limits.takeNotices().empty());
  // A damaged file is ignored.
  {
    ofstream out(file, ios::trunc);
    out << "garbage\nmouser requests 1 2 3\n";
  }
  limits.setStoragePath(file);
  assert(limits.snapshot(Vendor::Mouser, now).requestsLastDay == 0);
  limits.reset();
}

void testVendorOfferDecimalAndFormat() {
  assert(parseDecimalMicros("0.0144") == 14400);
  assert(parseDecimalMicros("12") == 12 * kMicrosPerUnit);
  assert(parseDecimalMicros("10000") == kMaximumUnitMicros);
  // The seventh decimal rounds the sixth half up.
  assert(parseDecimalMicros("0.0000005") == 1);
  assert(parseDecimalMicros("0.00000049") == 0);
  for (const char* bad : {"", ".5", "1.", "1e3", "-1", "1,5", " 1", "10000.000001", "1234567890123"}) {
    assert(!parseDecimalMicros(bad).has_value());
  }
  assert(formatMicros(14400) == "0.0144");
  assert(formatMicros(1220000) == "1.22");
  assert(formatMicros(5 * kMicrosPerUnit) == "5.00");
  assert(formatMicros(0) == "0.00");
  // Display prices: four decimals, six below 0.01, rounded half up.
  assert(formatPriceMicros(1816016) == "1.816");
  assert(formatPriceMicros(2570000) == "2.57");
  assert(formatPriceMicros(179050) == "0.1791");
  assert(formatPriceMicros(8520) == "0.00852");
  assert(formatPriceMicros(4600) == "0.0046");
  assert(isCurrencyCode("EUR"));
  assert(!isCurrencyCode("eur"));
  assert(!isCurrencyCode("EURO"));
  assert(!isCurrencyCode(""));
}

void testVendorOfferPriceText() {
  // As Mouser printed them in a live response, in USD, PLN and EUR.
  assert(parsePriceTextMicros("$0.10") == 100000);
  assert(parsePriceTextMicros("0,453 z\xC5\x82") == 453000);
  assert(parsePriceTextMicros("0.02 EUR") == 20000);
  assert(parsePriceTextMicros("\xE2\x82\xAC" "0,09") == 90000);
  // Both separators: the last is the decimal point.
  assert(parsePriceTextMicros("1.234,56 \xE2\x82\xAC") == 1234560000);
  assert(parsePriceTextMicros("$1,234.56") == 1234560000);
  // A no-break space groups thousands.
  assert(parsePriceTextMicros("1\xC2\xA0" "234,50 z\xC5\x82") == 1234500000);
  // One separator used several times groups thousands; past the unit price limit is refused.
  assert(parsePriceTextMicros("1,234,567") == std::nullopt);
  // One separator with three digits after it is unclear: refused without a hint, read with one.
  assert(!parsePriceTextMicros("9.999").has_value());
  assert(!parsePriceTextMicros("$1,234").has_value());
  assert(parsePriceTextMicros("9.999", '.') == 9999000);
  assert(parsePriceTextMicros("1,234 z\xC5\x82", ',') == 1234000);
  assert(parsePriceTextMicros("$1,234", '.') == 1234000000);
  // A hint that contradicts the number refuses it.
  assert(!parsePriceTextMicros("1.234,56", '.').has_value());
  assert(!parsePriceTextMicros("0,5", '.').has_value());
  // The hint comes from a price that leaves no doubt.
  assert(priceDecimalPoint("0,453 z\xC5\x82") == ',');
  assert(priceDecimalPoint("$0.10") == '.');
  assert(priceDecimalPoint("1.234,56 \xE2\x82\xAC") == ',');
  assert(priceDecimalPoint("1,234,567") == '.');
  assert(priceDecimalPoint("$1,234") == 0);
  assert(priceDecimalPoint("12") == 0);
  assert(priceDecimalPoint("call") == 0);
  for (const char* bad : {"", "zl", "-$1.00", "+1", ".5", "1,2,3", "1.234.5", "1,234.5,6", "1 2,5", "1x2"}) {
    assert(!parsePriceTextMicros(bad).has_value());
  }
}

void testVendorOfferLinks() {
  // Links as the vendors sent them in live answers.
  assert(vendorLinkAllowed("digikey", "https://www.digikey.de/en/products/detail/murata-electronics/GRM155R71C104KA88D/675947"));
  assert(vendorLinkAllowed("digikey", "https://www.digikey.com/en/products/detail/x/y/1"));
  assert(vendorLinkAllowed("digikey", "https://www.digikey.co.uk/en/products/detail/x/y/1"));
  assert(vendorLinkAllowed("mouser", "https://www.mouser.pl/en/ProductDetail/Murata-Electronics/GRM155R71C104KA88D?qs=8YPuuxuUzMJKePo9sU3A2g%3D%3D"));
  assert(vendorLinkAllowed("tme", "https://www.tme.eu/details/LM358DR"));
  // Another vendor's site, a look-alike host, a user name, a port, plain http or odd characters.
  for (const auto& [provider, url] : vector<pair<string, string>>{
           {"digikey", "https://www.mouser.com/ProductDetail/x"},
           {"digikey", "https://digikey.example.com/x"},
           {"digikey", "https://www.digikey.de.example.org/x"},
           {"digikey", "https://evil.com/www.digikey.de/x"},
           {"mouser", "https://user@www.mouser.pl/x"},
           {"mouser", "https://www.mouser.pl:8443/x"},
           {"mouser", "http://www.mouser.pl/x"},
           {"tme", "https://www.tme.com/details/x"},
           {"tme", "https://www.tme.eu/details/x\x1b]8;;"},
           {"tme", "https://www.tme.eu/details/a b"},
           {"tme", "https://WWW.TME.EU/details/x"},
           {"other", "https://www.tme.eu/details/x"},
           {"digikey", ""}}) {
    assert(!vendorLinkAllowed(provider, url));
  }
}

void testVendorOfferNetFromGross() {
  // TME sends gross prices with the VAT rate: 0.2202 EUR at 23 percent.
  assert(netFromGrossMicros(220200, "23.0") == 179024);
  assert(netFromGrossMicros(220200, "23") == 179024);
  assert(netFromGrossMicros(220200, "0") == 220200);
  assert(!netFromGrossMicros(220200, "101").has_value());
  assert(!netFromGrossMicros(220200, "-5").has_value());
  assert(!netFromGrossMicros(220200, "").has_value());
  assert(!netFromGrossMicros(-1, "23").has_value());
}

VendorOffer cutTapeOffer() {
  // DigiKey 490-3261-1-ND as the DE site priced it in EUR.
  VendorOffer offer;
  offer.provider = "digikey";
  offer.sku = "490-3261-1-ND";
  offer.currency = "EUR";
  offer.breaks = {{1, 90000}, {10, 22000}, {50, 14400}, {100, 12200}, {500, 8520}};
  return offer;
}

void testChooseBestOffer() {
  const std::time_t now = 1792750000;
  auto base = cutTapeOffer();
  base.fetchedAt = now;
  base.stock = 5000;
  auto cheap = base;  // Another vendor: cheaper per piece, but only 20 in stock
  cheap.provider = "tme";
  cheap.sku = "RES-0603";
  cheap.breaks = {{1, 50000}, {100, 9000}};
  cheap.stock = 20;
  auto other = base;  // Priced in another currency: never compared
  other.provider = "mouser";
  other.currency = "PLN";
  other.breaks = {{1, 1000}};
  auto notSold = base;
  notSold.provider = "mouser";
  notSold.orderable = false;
  notSold.breaks = {{1, 1000}};

  // 100 pieces: the cheaper vendor lacks the stock, so the one that can deliver wins.
  auto choice = chooseBestOffer({cheap, base, other, notSold}, 100, "EUR", now);
  assert(choice.has_value());
  assert(choice->offer.provider == "digikey");
  assert(choice->enoughStock);
  assert(!choice->oldPrice);
  assert(choice->cost.orderQuantity == 100);
  assert(choice->cost.totalMicros == 100 * 12200);

  // With enough stock on both, the lower total wins.
  cheap.stock = 1000;
  choice = chooseBestOffer({base, cheap}, 100, "EUR", now);
  assert(choice.has_value());
  assert(choice->offer.provider == "tme");
  assert(choice->cost.totalMicros == 100 * 9000);

  // An obsolete offer is still sold, but it comes after the offers the maker still makes, however cheap it is.
  auto obsoleteCheap = base;
  obsoleteCheap.provider = "mouser";
  obsoleteCheap.sku = "OBS-0603";
  obsoleteCheap.lifecycle = "Obsolete";
  obsoleteCheap.breaks = {{1, 1000}};
  choice = chooseBestOffer({base, cheap, obsoleteCheap}, 100, "EUR", now);
  assert(choice.has_value());
  assert(choice->offer.sku == cheap.sku);
  assert(!offerIsObsolete(choice->offer));
  assert(!choice->cheaperElsewhere);  // The cheaper obsolete offer is not offered as a saving.
  choice = chooseBestOffer({obsoleteCheap}, 100, "EUR", now);
  assert(choice.has_value());
  assert(choice->offer.sku == "OBS-0603");
  assert(choice->cost.totalMicros == 100 * 1000);

  // Only vendors that cannot supply the quantity: still the cheapest, flagged as low on stock.
  cheap.stock = 20;
  base.stock = 30;
  choice = chooseBestOffer({base, cheap}, 100, "EUR", now);
  assert(choice.has_value());
  assert(!choice->enoughStock);
  assert(choice->offer.provider == "tme");

  // An old price is still chosen, but flagged.
  base.fetchedAt = now - kOfferFreshSeconds - 1;
  choice = chooseBestOffer({base}, 1, "EUR", now);
  assert(choice.has_value());
  assert(choice->oldPrice);

  // Another currency or nothing orderable gives no choice; with no shared currency set, any currency counts.
  assert(!chooseBestOffer({other, notSold}, 1, "EUR", now).has_value());
  assert(chooseBestOffer({other}, 1, "", now).has_value());
  assert(!chooseBestOffer({base}, 0, "EUR", now).has_value());
  assert(!chooseBestOffer({}, 5, "EUR", now).has_value());
}

void testChooseBestOfferPrefersVendor() {
  const std::time_t now = 1792750000;
  auto digikey = cutTapeOffer();
  digikey.fetchedAt = now;
  digikey.stock = 5000;
  auto tme = digikey;
  tme.provider = "tme";
  tme.sku = "RES-0603";
  tme.breaks = {{1, 50000}, {100, 9000}};
  tme.productUrl = "https://www.tme.eu/details/RES-0603";

  // The preferred vendor wins even when the other is cheaper, and the saving is reported.
  auto choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value());
  assert(choice->offer.provider == "digikey");
  assert(!choice->notPreferred);
  assert(choice->cheaperElsewhere);
  assert(choice->cheaperOffer.provider == "tme");
  assert(choice->cheaperCost.totalMicros == 100 * 9000);
  assert(choice->cost.totalMicros == 100 * 12200);

  // Without a preference the cheapest wins and nothing is cheaper.
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now);
  assert(choice.has_value());
  assert(choice->offer.provider == "tme");
  assert(!choice->cheaperElsewhere);
  assert(!choice->notPreferred);

  // A preferred vendor without enough stock gives way, and the fallback is flagged.
  digikey.stock = 10;
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value());
  assert(choice->offer.provider == "tme");
  assert(choice->notPreferred);

  // A cheaper offer that is out of stock is no saving.
  digikey.stock = 5000;
  tme.stock = 5;
  choice = chooseBestOffer({tme, digikey}, 100, "EUR", now, "digikey");
  assert(choice.has_value());
  assert(choice->offer.provider == "digikey");
  assert(!choice->cheaperElsewhere);

  // TME opens its search for the number; other vendors keep their own page.
  assert(vendorPurchaseUrl(tme) == "https://www.tme.eu/en/katalog/?search=RES-0603");
  tme.sku = "A B/1";
  assert(vendorPurchaseUrl(tme) == "https://www.tme.eu/en/katalog/?search=A%20B%2F1");
  digikey.productUrl = "https://www.digikey.de/x";
  assert(vendorPurchaseUrl(digikey) == "https://www.digikey.de/x");
  // DigiKey's search for a part number, used when DigiKey stored no page. Spaces, slashes and non-ASCII bytes are
  // escaped, so the number stays one search term.
  assert(digiKeySearchUrl("8300029995B") == "https://www.digikey.com/en/products/result?keywords=8300029995B");
  assert(digiKeySearchUrl("R 10/k&x") == "https://www.digikey.com/en/products/result?keywords=R%2010%2Fk%26x");
  assert(digiKeySearchUrl("W\xC3\xBC" "rth") == "https://www.digikey.com/en/products/result?keywords=W%C3%BCrth");
  assert(digiKeySearchUrl("").empty());

  // The project's choice lives beside its suggestions.
  map<string, string> enrichment;
  assert(bomPreferredVendor(enrichment).empty());
  assert(bomPreferredProvider(enrichment).empty());
  enrichment[kBomPreferredVendorKey] = "any";
  assert(bomPreferredVendor(enrichment) == "any");
  assert(bomPreferredProvider(enrichment).empty());
  enrichment[kBomPreferredVendorKey] = "mouser";
  assert(bomPreferredProvider(enrichment) == "mouser");
}

void testBomShortageCsvWithOffers() {
  KicadBomFile bom;
  bom.ok = true;
  BomLine line;
  line.designation = "10k";
  line.footprint = "R_0603_1608Metric";
  line.designators = {"R1"};
  line.quantityPerBoard = 7;
  bom.lines.push_back(line);
  BomLine covered = line;
  covered.designation = "1k";
  covered.designators = {"R2"};
  bom.lines.push_back(covered);
  InventoryItem stocked;
  stocked.id = "stocked-1k";
  stocked.partName = "RES 1K OHM 0603";
  stocked.category = "Resistors";
  stocked.quantity = 10;
  stocked.parameters = {{"Resistance", "1 kOhms"}, {"Package / Case", "0603 (1608 Metric)"}};
  const auto analysis = analyzeBom(bom, {stocked}, 1, {});

  auto offer = cutTapeOffer();
  offer.productUrl = "https://www.digikey.de/en/products/detail/x/490-3261-1-ND";
  uint64_t asked = 0;
  const BomPurchaseFinder finder = [&](const BomLine& wanted, const BomMatch&, uint64_t toBuy) -> optional<PurchaseChoice> {
    if (wanted.designation != "10k") return nullopt;
    asked = toBuy;
    PurchaseChoice choice;
    choice.offer = offer;
    choice.cost = offerCost(offer, toBuy);
    return choice;
  };
  const auto csv = buildBomShortageCsv(analysis, {}, finder);
  assert(csv.rows == 1);
  assert(csv.pricedRows == 1);
  assert(asked == 7);
  assert(csv.text.find("Suggestion check,Vendor,Vendor part number,Order quantity,Unit price,Order total,Currency,Link,Cheaper elsewhere\r\n") !=
         string::npos);
  // 7 pieces at the quantity-1 break of 0.09 each.
  assert(csv.text.find(",\"DigiKey\",\"490-3261-1-ND\",7,0.09,0.63,\"EUR\",\"https://www.digikey.de/en/products/detail/x/490-3261-1-ND\",\"\"\r\n") !=
         string::npos);
  assert(csv.totalMicros == 7 * 90000);
  assert(csv.purchaseCurrency == "EUR");

  // Mouser's price is shown and not stored, and a file is storage.
  offer.provider = kVendorProviderMouser;
  const auto unpriced = buildBomShortageCsv(analysis, {}, finder);
  assert(unpriced.pricedRows == 0);
  assert(unpriced.totalMicros == 0);
  assert(unpriced.text.find(",\"Mouser\",\"490-3261-1-ND\",7,,,,\"https://www.digikey.de/en/products/detail/x/490-3261-1-ND\",\"\"\r\n") !=
         string::npos);

  // A line without an offer keeps empty cells in the same columns.
  const auto none = buildBomShortageCsv(analysis, {}, [](const BomLine&, const BomMatch&, uint64_t) { return optional<PurchaseChoice>(); });
  assert(none.pricedRows == 0);
  assert(none.text.find(",\"\",\"\",\"\",,,,,,,,\r\n") != string::npos);
}

void testVendorOfferPriceBreaksAndFreshness() {
  vector<PriceBreak> breaks = {{100, 12200}, {0, 5}, {1, 90000}, {10, 0}, {100, 99}, {10, 22000}};
  assert(normalizePriceBreaks(breaks));
  assert(breaks.size() == 3);
  assert(breaks[0].quantity == 1);
  assert(breaks[1].quantity == 10);
  assert(breaks[2].quantity == 100);
  assert(breaks[2].unitMicros == 12200);
  vector<PriceBreak> none = {{0, 1}, {5, 0}};
  assert(!normalizePriceBreaks(none));
  assert(none.empty());

  VendorOffer offer = cutTapeOffer();
  const std::time_t now = 1792750000;
  offer.fetchedAt = now - kOfferFreshSeconds;
  assert(offerIsFresh(offer, now));
  offer.fetchedAt = now - kOfferFreshSeconds - 1;
  assert(!offerIsFresh(offer, now));
  offer.fetchedAt = now + 60;
  assert(!offerIsFresh(offer, now));
  offer.fetchedAt = 0;
  assert(!offerIsFresh(offer, now));
}

void testVendorOfferCost() {
  const auto offer = cutTapeOffer();
  // 90 pieces fall in the 50 break.
  const auto ninety = offerCost(offer, 90);
  assert(ninety.priced);
  assert(ninety.orderQuantity == 90);
  assert(ninety.extra == 0);
  assert(ninety.unitMicros == 14400);
  assert(ninety.totalMicros == 1296000);
  assert(!offerCost(offer, 0).priced);

  // A reel: the minimum order and the multiple raise the order; the reeling fee is added once.
  VendorOffer reel;
  reel.breaks = {{2500, 105800}};
  reel.minimumOrder = 2500;
  reel.multiple = 2500;
  const auto one = offerCost(reel, 1);
  assert(one.priced);
  assert(one.orderQuantity == 2500);
  assert(one.extra == 2499);
  assert(offerCost(reel, 2501).orderQuantity == 5000);
  reel.reelingFeeMicros = 5500000;
  assert(offerCost(reel, 1).totalMicros == 2500 * 105800 + 5500000);

  // No break at or below the order: not priced.
  VendorOffer fromTen;
  fromTen.breaks = {{10, 1000}};
  assert(!offerCost(fromTen, 5).priced);
  assert(!offerCost(fromTen, kMaximumOrderQuantity + 1).priced);
}

void testVendorOfferDescribe() {
  const std::time_t now = 1792750000;
  auto offer = cutTapeOffer();
  offer.packaging = "Cut Tape (CT)";
  offer.stock = 1200;
  offer.fetchedAt = now - 60;
  auto line = describeOffer(offer, "EUR", now);
  assert(line.sku == "490-3261-1-ND");
  assert(line.price == "0.09 EUR");
  assert(line.facts == "1200 in stock, Cut Tape");
  assert(line.status == OfferStatus::None);
  assert(line.statusWord.empty());

  // A reel starts at its first break; the fee and a non-ASCII mark are handled.
  VendorOffer reel = offer;
  reel.breaks = {{10000, 4600}};
  reel.packaging = "Digi-Reel\xC2\xAE";
  reel.stock.reset();
  reel.reelingFeeMicros = 5500000;
  line = describeOffer(reel, "EUR", now);
  assert(line.price == "0.0046 EUR");
  assert(line.facts == "stock unknown, Digi-Reel, from 10000 pcs, reel fee 5.50 EUR");
  // A minimum order above the first break is where buying starts.
  reel.breaks = {{1, 4600}};
  reel.minimumOrder = 2500;
  assert(describeOffer(reel, "EUR", now).facts == "stock unknown, Digi-Reel, from 2500 pcs, reel fee 5.50 EUR");
  // Mouser and TME send no packaging: the line still has the part number, and the facts no gap.
  VendorOffer tme;
  tme.provider = "tme";
  tme.sku = "SYN-OPA-0200";
  tme.currency = "PLN";
  tme.breaks = {{2, 1816016}};
  tme.stock = 7916;
  line = describeOffer(tme, "PLN", now);
  assert(line.sku == "SYN-OPA-0200");
  assert(line.price == "1.816 PLN");
  assert(line.facts == "7916 in stock, from 2 pcs");

  // Not sold outranks another currency, which outranks an old price.
  offer.fetchedAt = now - kOfferFreshSeconds - 1;
  assert(describeOffer(offer, "EUR", now).statusWord == "Old price");
  assert(describeOffer(offer, "PLN", now).statusWord == "Other currency");
  // With no shared currency chosen, nothing is another currency.
  assert(describeOffer(offer, "", now).status == OfferStatus::OldPrice);
  // An obsolete part is End of life: it outranks an old price, and another currency outranks it.
  offer.lifecycle = "Obsolete";
  assert(lifecycleIsObsolete("OBSOLETE"));
  assert(!lifecycleIsObsolete("Not For New Designs"));
  assert(!lifecycleIsObsolete(""));
  assert(describeOffer(offer, "EUR", now).status == OfferStatus::EndOfLife);
  assert(describeOffer(offer, "EUR", now).statusWord == "End of life");
  assert(describeOffer(offer, "", now).status == OfferStatus::EndOfLife);
  assert(describeOffer(offer, "PLN", now).status == OfferStatus::OtherCurrency);
  offer.orderable = false;
  assert(describeOffer(offer, "PLN", now).status == OfferStatus::NotSold);
  assert(describeOffer(offer, "PLN", now).statusWord == "Not sold");
}

void testVendorOfferStoreRoundTrip() {
  const auto directory = testTempRoot() / "inventatory-vendor-offer-store";
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);
  const auto path = vendorOfferDatabasePath(directory);
  assert(path.filename() == "vendor-offers.db");

  // No file yet: no offers, and no error.
  vector<VendorOffer> loaded;
  string error;
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.empty());

  auto cut = cutTapeOffer();
  cut.stock = 1200;
  cut.productUrl = "https://www.digikey.de/en/products/detail/synthetic/SYN-CAP-0100/1";
  cut.packaging = "Cut Tape (CT)";
  cut.lifecycle = "Active";
  cut.fetchedAt = 1792750000;
  VendorOffer reel = cut;
  reel.sku = "SYN-0100-6-ND";
  reel.stock.reset();
  reel.reelingFeeMicros = 5500000;
  reel.minimumOrder = 1;
  reel.multiple = 1;
  reel.orderable = false;
  assert(saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut, reel}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.size() == 2);
  assert(loaded[0].sku == "490-3261-1-ND");
  assert(loaded[0].currency == "EUR");
  assert(loaded[0].stock == 1200ULL);
  assert(loaded[0].breaks.size() == 5);
  assert(loaded[0].breaks[2].quantity == 50);
  assert(loaded[0].breaks[2].unitMicros == 14400);
  assert(loaded[0].productUrl == cut.productUrl);
  assert(loaded[0].packaging == "Cut Tape (CT)");
  assert(loaded[0].lifecycle == "Active");
  assert(loaded[0].orderable);
  assert(loaded[0].fetchedAt == 1792750000);
  assert(!loaded[0].reelingFeeMicros.has_value());
  assert(loaded[1].sku == "SYN-0100-6-ND");
  assert(!loaded[1].stock.has_value());
  assert(loaded[1].reelingFeeMicros == 5500000);
  assert(!loaded[1].orderable);
  // Another lookup or vendor sees nothing of these.
  assert(loadVendorOffers(path, "mouser", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.empty());

  // A refresh replaces the offers of that lookup only.
  cut.breaks = {{1, 80000}};
  assert(saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.size() == 1);
  assert(loaded[0].breaks.size() == 1);
  assert(loaded[0].breaks[0].unitMicros == 80000);

  // An incomplete offer fails the save and leaves the saved ones as they were.
  VendorOffer incomplete = cut;
  incomplete.currency = "euro";
  assert(!saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {incomplete}, &error));
  assert(loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(loaded.size() == 1);
  assert(!saveVendorOffers(path, "", "SYN-0100-1-ND", {cut}, &error));

  // A file from a newer release is refused, not overwritten.
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "PRAGMA user_version = 2"));
  }
  assert(!loadVendorOffers(path, "digikey", "SYN-0100-1-ND", loaded, &error));
  assert(error.find("newer") != string::npos);
  assert(!saveVendorOffers(path, "digikey", "SYN-0100-1-ND", {cut}, &error));
  filesystem::remove_all(directory, cleanupError);
}

// Mouser's terms do not let its prices be stored. The number and the link are enough to order the part later.
void testMouserOffersAreSavedWithoutPrices() {
  const auto directory = testTempRoot() / "vendor-offers-mouser";
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);
  filesystem::create_directories(directory);
  const auto path = vendorOfferDatabasePath(directory);
  auto offer = cutTapeOffer();
  offer.provider = "mouser";
  offer.sku = "603-RC0603FR-0710KL";
  offer.productUrl = "https://www.mouser.com/ProductDetail/603-RC0603FR-0710KL";
  offer.stock = 1200;
  offer.minimumOrder = 5;
  offer.multiple = 5;
  offer.packaging = "Cut Tape";
  offer.lifecycle = "Active";
  string error;
  assert(saveVendorOffers(path, "mouser", "RC0603FR-0710KL", {offer}, &error));
  vector<VendorOffer> loaded;
  assert(loadVendorOffers(path, "mouser", "RC0603FR-0710KL", loaded, &error));
  assert(loaded.size() == 1);
  assert(loaded[0].sku == offer.sku);
  assert(loaded[0].productUrl == offer.productUrl);
  assert(loaded[0].minimumOrder == 5);
  assert(loaded[0].breaks.empty());
  assert(loaded[0].currency.empty());
  assert(!loaded[0].stock.has_value());
  assert(loaded[0].packaging.empty());
  assert(offerCost(loaded[0], 7).orderQuantity == 10);
  assert(!offerCost(loaded[0], 7).priced);
  assert(!orderableOffer(loaded[0], 7).has_value());
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    SqliteStatement count;
    assert(sqliteApi().prepare_v2(connection.db, "SELECT count(*) FROM vendor_offer_breaks", -1, &count.stmt, nullptr) == SQLITE_OK);
    assert(sqliteApi().step(count.stmt) == SQLITE_ROW);
    assert(sqliteApi().column_int64(count.stmt, 0) == 0);
    // What an older version has saved stays, and is read as before.
    assert(execSql(connection, "UPDATE vendor_offers SET currency = 'EUR'"));
    assert(execSql(connection, "INSERT INTO vendor_offer_breaks VALUES ('mouser', 'RC0603FR-0710KL', 0, 1, 80000)"));
  }
  assert(loadVendorOffers(path, "mouser", "RC0603FR-0710KL", loaded, &error));
  assert(loaded.size() == 1);
  assert(loaded[0].breaks.size() == 1);
  filesystem::remove_all(directory, cleanupError);
}

}  // namespace

void inventatory_test::registerVendorTests(TestList& tests) {
  tests.add("vendor", "ChooseBestOffer", testChooseBestOffer);
  tests.add("vendor", "ChooseBestOfferPrefersVendor", testChooseBestOfferPrefersVendor);
  tests.add("vendor", "BomShortageCsvWithOffers", testBomShortageCsvWithOffers);
  tests.add("vendor", "VendorRateLimitCountsAndWarns", testVendorRateLimitCountsAndWarns);
  tests.add("vendor", "VendorRateLimitFullWindowSaysWhenItEnds", testVendorRateLimitFullWindowSaysWhenItEnds);
  tests.add("vendor", "VendorRateLimitServerAnswerBlocks", testVendorRateLimitServerAnswerBlocks);
  tests.add("vendor", "VendorRateLimitServerQuotaRaisesCount", testVendorRateLimitServerQuotaRaisesCount);
  tests.add("vendor", "VendorRateLimitWithoutPublishedLimit", testVendorRateLimitWithoutPublishedLimit);
  tests.add("vendor", "VendorRateLimitPersistence", testVendorRateLimitPersistence);
  tests.add("vendor", "VendorOfferDecimalAndFormat", testVendorOfferDecimalAndFormat);
  tests.add("vendor", "VendorOfferPriceText", testVendorOfferPriceText);
  tests.add("vendor", "VendorOfferNetFromGross", testVendorOfferNetFromGross);
  tests.add("vendor", "VendorOfferLinks", testVendorOfferLinks);
  tests.add("vendor", "VendorOfferPriceBreaksAndFreshness", testVendorOfferPriceBreaksAndFreshness);
  tests.add("vendor", "VendorOfferCost", testVendorOfferCost);
  tests.add("vendor", "VendorOfferDescribe", testVendorOfferDescribe);
  tests.add("vendor", "MouserOffersAreSavedWithoutPrices", testMouserOffersAreSavedWithoutPrices);
  tests.add("vendor", "VendorOfferStoreRoundTrip", testVendorOfferStoreRoundTrip);
}
