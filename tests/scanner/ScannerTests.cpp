// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// Scan R1 tests: the scan event step and its retry after a failed save, device sync requests,
// the local HTTP server, credentials, mDNS and firmware delivery.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "core/text/HexText.h"
#include "support/InventoryFixtures.h"
#include "support/TestRegistry.h"

#include "core/inventory/SameNameParts.h"
#include "core/bom/BomProjectStore.h"
#include "core/inventory/Inventory.h"
#include "app/common/AppActionSupport.h"
#include "app/inventory/Stocktake.h"
#include "app/persistence/InventorySaver.h"
#include "app/scanner/ScannerEventStep.h"
#include "platform/system/Console.h"
#include "core/inventory/InventoryInternals.h"
#include "core/storage/InventorySqlite.h"
#ifdef near
#undef near
#endif
#include "core/scanner/InventatoryScanFirmware.h"
#include "core/scanner/InventatoryScanProtocol.h"
#include "platform/scanner/HttpServer.h"
#include "platform/scanner/ScanFirmwareCourier.h"
#include "platform/security/CredentialStore.h"
#ifdef near
#undef near
#endif
#include "label_printer/core/LabelPrinter.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#endif

using namespace inventatory;
using namespace inventatory_test;
using namespace std;
namespace {

#ifndef _WIN32
// Non-private addresses are refused before any D-Bus traffic, so the results do not depend on
// whether avahi-daemon runs on the test machine.
void testLinuxMdnsRefusesNonPrivateInterfaces() {
  MdnsService service;
  service.stop();  // stop() without a prior start() is a no-op
  assert(!service.running());
  assert(!service.start(4567, "127.0.0.1"));       // loopback is never advertised
  assert(!service.start(4567, "0.0.0.0"));         // wildcard is not a private LAN address
  assert(!service.start(4567, ""));                // no bound address
  assert(!service.start(4567, "not-an-address"));  // not parseable as an interface address
  assert(!service.start(4567, "203.0.113.77"));    // documentation range: public, never assigned
  assert(!service.running());
  service.stop();
  service.stop();  // stop() is idempotent
  assert(!service.running());
}

#endif

bool setScannerTestAddress(sockaddr_in& address) {
  const auto privateAddresses = privateLocalAddresses();
  const string host = privateAddresses.empty() ? "127.0.0.1" : privateAddresses.front();
#ifdef _WIN32
  return InetPtonA(AF_INET, host.c_str(), &address.sin_addr) == 1;
#else
  return inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1;
#endif
}

string sendLocalHttpRequest(uint16_t port, const string& request, int receiveTimeout = 3000) {
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(port);
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  assert(send(client, request.data(), static_cast<int>(request.size()), 0) == static_cast<int>(request.size()));

#ifdef _WIN32
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout));
#else
  timeval timeout{};
  timeout.tv_sec = receiveTimeout / 1000;
  timeout.tv_usec = (receiveTimeout % 1000) * 1000;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
  string response;
  array<char, 1024> buffer{};
  int received = 0;
  while ((received = recv(client, buffer.data(), static_cast<int>(buffer.size()), 0)) > 0) {
    response.append(buffer.data(), static_cast<size_t>(received));
  }
  closeSocket(client);
  return response;
}

// A free port, so tests never rely on a fixed one. Another process may claim it before start();
// the server then falls forward, and tests read the real port from port(). Ports within 20 of an
// earlier one handed out in this run are skipped.
uint16_t freeScannerTestPort() {
  static set<uint16_t> handedOut;
#ifdef _WIN32
  WSADATA winsock{};
  assert(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
#endif
  uint16_t chosen = 0;
  for (int attempt = 0; attempt < 100 && chosen == 0; ++attempt) {
    NativeSocket probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(probe != kInvalidSocket);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    assert(setScannerTestAddress(address));
    address.sin_port = 0;  // Let the OS pick an unused port.
    assert(::bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t addressSize = sizeof(address);
    assert(getsockname(probe, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0);
    closeSocket(probe);
    const uint16_t port = ntohs(address.sin_port);
    bool clear = port <= 65535 - 40;
    for (const uint16_t used : handedOut) {
      if (port + 20 > used && port < used + 20) clear = false;
    }
    if (clear) chosen = port;
  }
#ifdef _WIN32
  WSACleanup();
#endif
  assert(chosen != 0);
  handedOut.insert(chosen);
  return chosen;
}

NativeSocket connectSlowLocalClient(uint16_t port) {
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(port);
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  const string partialRequest = "POST /api/v1/device/sync HTTP/1.1\r\nHost: 127.0.0.1\r\n";
  assert(send(client, partialRequest.data(), static_cast<int>(partialRequest.size()), 0) ==
         static_cast<int>(partialRequest.size()));
  return client;
}

string signedSyncRequest(const string& token, const string& deviceId, uint64_t counter, const string& body) {
  ostringstream request;
  request << "POST /api/v1/device/sync HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n";
  request << "Content-Length: " << body.size() << "\r\n";
  request << "X-Inventatory-Protocol: " << kInventatoryScanTransportProtocolVersion << "\r\n";
  request << "X-Inventatory-Device: " << deviceId << "\r\n";
  request << "X-Inventatory-Counter: " << counter << "\r\n";
  request << "X-Inventatory-Mac: " << deviceRequestMac(token, "POST", "/api/v1/device/sync", deviceId, counter, body)
          << "\r\n\r\n";
  request << body;
  return request.str();
}

void testDeviceSyncRetryBackoff() {
  using app_actions::deviceSyncRetryDelay;
  assert(deviceSyncRetryDelay(1) == chrono::seconds(2));
  assert(deviceSyncRetryDelay(2) == chrono::seconds(4));
  assert(deviceSyncRetryDelay(3) == chrono::seconds(8));
  assert(deviceSyncRetryDelay(5) == chrono::seconds(32));
  assert(deviceSyncRetryDelay(6) == chrono::seconds(60));
  assert(deviceSyncRetryDelay(1000) == chrono::seconds(60));
  assert(deviceSyncRetryDelay(0) == chrono::seconds(2));
}

// Rejected requests must not reach the sync callback or use up the replay counter.
// A stale lower counter is refused like an exact replay.
void testScannerHttpNegativeCases() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-negative-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"negative-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(), onSync));
  const auto port = server.port();

  const auto expectRejected = [&](const string& request, const char* statusLine) {
    const auto response = sendLocalHttpRequest(port, request);
    assert(response.rfind(statusLine, 0) == 0);
    assert(syncCalls == 0);
  };
  // Replaces one header value in a request from signedSyncRequest.
  const auto withHeader = [](string request, const string& name, const string& value) {
    const auto begin = request.find(name + ": ");
    assert(begin != string::npos);
    const auto valueBegin = begin + name.size() + 2U;
    const auto end = request.find("\r\n", valueBegin);
    assert(end != string::npos);
    request.replace(valueBegin, end - valueBegin, value);
    return request;
  };
  const auto withoutHeader = [](string request, const string& name) {
    const auto begin = request.find(name + ": ");
    assert(begin != string::npos);
    const auto end = request.find("\r\n", begin);
    assert(end != string::npos);
    request.erase(begin, end + 2U - begin);
    return request;
  };
  const string syncPath = "/api/v1/device/sync";

  // Routing: only POST on the sync path is served; everything else is a 404.
  expectRejected("GET " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                 "HTTP/1.1 404 Not Found");
  expectRejected("PUT " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                 "HTTP/1.1 404 Not Found");
  expectRejected("POST /api/v1/device/unknown HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
                 "HTTP/1.1 404 Not Found");
  expectRejected("GET /index.html HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n", "HTTP/1.1 404 Not Found");

  // Framing: chunked bodies and oversized declared bodies are refused before any authentication.
  expectRejected("POST " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n",
                 "HTTP/1.1 400 Bad Request");
  expectRejected("POST " + syncPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 1073741824\r\n\r\n",
                 "HTTP/1.1 413 Payload Too Large");

  // Authentication: each mutated request must be a 401 and must not reach the callback.
  const auto base = signedSyncRequest(token, deviceId, 70, body);
  const string protocolValue = to_string(kInventatoryScanTransportProtocolVersion);
  expectRejected(withHeader(base, "X-Inventatory-Protocol", protocolValue + "9"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withoutHeader(base, "X-Inventatory-Protocol"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withoutHeader(base, "X-Inventatory-Device"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Counter", "abc"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Counter", "99999999999999999999999"), "HTTP/1.1 401 Unauthorized");
  expectRejected(signedSyncRequest(token, deviceId, 0, body), "HTTP/1.1 401 Unauthorized");  // counter 0 is invalid

  const auto mac = deviceRequestMac(token, "POST", syncPath, deviceId, 70, body);
  assert(mac.size() == 64U);
  expectRejected(withHeader(base, "X-Inventatory-Mac", mac.substr(0, mac.size() - 2U)), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", mac + "00"), "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", string(mac.size(), 'z')), "HTTP/1.1 401 Unauthorized");
  string upperMac = mac;
  for (auto& character : upperMac) {
    if (character >= 'a' && character <= 'f') character = static_cast<char>(character - 'a' + 'A');
  }
  if (upperMac != mac) expectRejected(withHeader(base, "X-Inventatory-Mac", upperMac), "HTTP/1.1 401 Unauthorized");

  // A MAC computed for a different path, method or body is not valid for this request.
  expectRejected(withHeader(base, "X-Inventatory-Mac",
                            deviceRequestMac(token, "POST", "/api/v1/device/other", deviceId, 70, body)),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", deviceRequestMac(token, "GET", syncPath, deviceId, 70, body)),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac",
                            deviceRequestMac(token, "POST", syncPath, deviceId, 70, body + " ")),
                 "HTTP/1.1 401 Unauthorized");
  expectRejected(withHeader(base, "X-Inventatory-Mac", deviceRequestMac(token, "POST", syncPath, deviceId, 71, body)),
                 "HTTP/1.1 401 Unauthorized");

  // Wrong identity, in the header or the body, is rejected before the counter is reserved.
  expectRejected(signedSyncRequest(token, "r1-other", 72, body), "HTTP/1.1 400 Bad Request");
  string otherDeviceBody = body;
  const auto deviceInBody = otherDeviceBody.find("r1-secure");
  assert(deviceInBody != string::npos);
  otherDeviceBody.replace(deviceInBody, 9U, "r1-other");
  expectRejected(signedSyncRequest(token, deviceId, 73, otherDeviceBody), "HTTP/1.1 400 Bad Request");

  // An invalid or empty token never yields a MAC, so nothing can authenticate against it.
  assert(deviceRequestMac("", "POST", syncPath, deviceId, 1, body).empty());
  assert(deviceRequestMac("zz", "POST", syncPath, deviceId, 1, body).empty());

  // Rejections used no counter: 100 is accepted, a lower or repeated one gets 409,
  // and 101 is accepted.
  const auto accepted = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 100, body));
  assert(accepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 1);
  const auto stale = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 99, body));
  assert(stale.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  const auto replay = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 100, body));
  assert(replay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 1);
  const auto next = sendLocalHttpRequest(port, signedSyncRequest(token, deviceId, 101, body));
  assert(next.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 2);

  server.stop();
  filesystem::remove_all(stateDirectory, cleanupError);
}

#ifndef _WIN32
void ignoreTestSignal(int) {}

vector<long> currentTaskIds() {
  vector<long> ids;
  error_code ec;
  for (const auto& entry : filesystem::directory_iterator("/proc/self/task", ec)) {
    ids.push_back(strtol(entry.path().filename().string().c_str(), nullptr, 10));
  }
  return ids;
}

// A signal (terminal resize, a second launch) can interrupt select()/recv()/send() with EINTR.
// That must not drop the pending device request or lose the response.
void testScannerServerSurvivesSignals() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-signal-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"signal-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };

  struct sigaction handler{};
  handler.sa_handler = ignoreTestSignal;
  sigemptyset(&handler.sa_mask);
  handler.sa_flags = 0;  // deliberately no SA_RESTART
  struct sigaction previous{};
  assert(sigaction(SIGUSR1, &handler, &previous) == 0);

  const auto tasksBefore = currentTaskIds();
  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(), onSync));
  vector<long> serverTasks;
  for (const long id : currentTaskIds()) {
    if (find(tasksBefore.begin(), tasksBefore.end(), id) == tasksBefore.end()) serverTasks.push_back(id);
  }
  assert(!serverTasks.empty());

  atomic<bool> signalling{true};
  atomic<int> signalRounds{0};
  thread signaller([&] {
    while (signalling.load()) {
      for (const long id : serverTasks) syscall(SYS_tgkill, getpid(), id, SIGUSR1);
      ++signalRounds;
      this_thread::sleep_for(chrono::milliseconds(2));
    }
  });

  const string request = signedSyncRequest(token, deviceId, 1, body);
  NativeSocket client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(client != kInvalidSocket);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  assert(setScannerTestAddress(address));
  address.sin_port = htons(server.port());
  assert(connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
  const size_t half = request.size() / 2;
  assert(send(client, request.data(), half, 0) == static_cast<ssize_t>(half));
  const int roundsBefore = signalRounds.load();
  assert(waitFor([&] { return signalRounds.load() > roundsBefore + 100; }));  // They hit the reader meanwhile.
  assert(send(client, request.data() + half, request.size() - half, 0) == static_cast<ssize_t>(request.size() - half));
  timeval timeout{};
  timeout.tv_sec = 3;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  string response;
  array<char, 1024> buffer{};
  ssize_t received = 0;
  while ((received = recv(client, buffer.data(), buffer.size(), 0)) > 0) {
    response.append(buffer.data(), static_cast<size_t>(received));
  }
  closeSocket(client);
  signalling.store(false);
  signaller.join();
  assert(response.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 1);

  server.stop();
  assert(sigaction(SIGUSR1, &previous, nullptr) == 0);
  filesystem::remove_all(stateDirectory, cleanupError);
}

#endif

void testScannerCredentialResolution() {
  using namespace app_actions;

  const string validLower(64, 'a');
  const string validUpper(64, 'F');
  assert(validScannerToken(validLower));
  assert(validScannerToken(validUpper));
  assert(!validScannerToken(""));
  assert(!validScannerToken(string(63, '0')));
  assert(!validScannerToken(string(65, '0')));
  assert(!validScannerToken(string(63, '0') + 'g'));
  assert(!validScannerToken(string(63, '0') + ' '));

  // Every branch of the pure resolution, including an unavailable credential store.
  {
    struct Row {
      CredentialReadStatus lookup;
      optional<string> secret;
      bool setupComplete;
      string deviceId;
      WorkspaceScannerCredentialStatus expected;
      bool expectUnavailable;
    };
    const vector<Row> table = {
        {CredentialReadStatus::Found, validLower, false, "", WorkspaceScannerCredentialStatus::Loaded, false},
        {CredentialReadStatus::Found, validLower, true, "r1", WorkspaceScannerCredentialStatus::Loaded, false},
        {CredentialReadStatus::Found, "short", false, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::Found, nullopt, false, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::NotFound, nullopt, false, "", WorkspaceScannerCredentialStatus::NotPaired, false},
        {CredentialReadStatus::NotFound, nullopt, false, "  ", WorkspaceScannerCredentialStatus::NotPaired, false},
        {CredentialReadStatus::NotFound, nullopt, true, "", WorkspaceScannerCredentialStatus::RequiresPairing, false},
        {CredentialReadStatus::NotFound, nullopt, false, "r1", WorkspaceScannerCredentialStatus::RequiresPairing,
         false},
        // An unreadable store never yields a fresh credential, which would replace the real token.
        // It is reported as unavailable, with or without a pairing.
        {CredentialReadStatus::Unavailable, nullopt, false, "", WorkspaceScannerCredentialStatus::RequiresPairing,
         true},
        {CredentialReadStatus::Unavailable, nullopt, true, "r1", WorkspaceScannerCredentialStatus::RequiresPairing,
         true},
        {CredentialReadStatus::Unavailable, validLower, false, "", WorkspaceScannerCredentialStatus::RequiresPairing,
         true},
    };
    for (const auto& row : table) {
      InventatoryScanConfig rowConfig;
      rowConfig.setupComplete = row.setupComplete;
      rowConfig.deviceId = row.deviceId;
      const auto outcome = resolveScannerCredential(CredentialLookup{row.lookup, row.secret}, rowConfig);
      assert(outcome.status == row.expected);
      assert(outcome.credentialStoreUnavailable == row.expectUnavailable);
      assert(outcome.token.has_value() == (row.expected == WorkspaceScannerCredentialStatus::Loaded));
    }
  }

#ifdef __linux__
  // CTest runs this case again in a separate process with no session bus.
  if (std::getenv("INVENTATORY_TEST_OFFLINE_KEYRING")) {
    const auto workspace = testTempRoot() / "offline-keyring";
    const auto lookup = CredentialStore::lookupForWorkspace(workspace, kInventatoryScanTokenCredential);
    assert(lookup.status == CredentialReadStatus::Unavailable);
    assert(!lookup.secret);
    const auto outcome = resolveWorkspaceScannerCredential(workspace, InventatoryScanConfig{});
    assert(outcome.credentialStoreUnavailable);
    assert(outcome.status == WorkspaceScannerCredentialStatus::RequiresPairing);
    assert(!outcome.token);
  }
#endif
}

void testScannerCredentialStorage() {
  using namespace app_actions;
  if (!credentialStoreAvailable()) {
    skipMissingCredentialStore("scanner credential storage");
    return;
  }
  // A valid synthetic token with a distinctive prefix checked by CTest.
  const string validLower = "d00dcafe1234beef" + string(48, 'a');
  const auto testBase = testTempRoot() / "inventatory-credential-resolution-test";
  const auto workspace = testBase / ("workspace-" + to_string(static_cast<unsigned long long>(
                                                        chrono::steady_clock::now().time_since_epoch().count())));
  error_code cleanupError;
  filesystem::remove_all(testBase, cleanupError);
  assert(filesystem::create_directories(workspace));

  // Also runs when an assert fails, so the keyring never keeps this workspace's token.
  const TestCleanup cleanupGuard([workspace, testBase] {
    CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential);
    error_code ec;
    filesystem::remove_all(testBase, ec);
  });
  CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential);

  InventatoryScanConfig config;
  auto res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::NotPaired);
  assert(!res.token.has_value());

  config = {};
  config.setupComplete = true;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing);
  assert(!res.token.has_value());

  config = {};
  config.deviceId = "r1-secure";
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing);
  assert(!res.token.has_value());

  config = {};
  config.deviceId = "   ";
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::NotPaired);
  assert(!res.token.has_value());

  assert(CredentialStore::writeForWorkspace(workspace, kInventatoryScanTokenCredential, validLower));
  config = {};
  config.setupComplete = false;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::Loaded);
  assert(res.token.has_value());
  assert(*res.token == validLower);

  config = {};
  config.setupComplete = true;
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::Loaded);
  assert(res.token.has_value());
  assert(*res.token == validLower);
  assert(CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential));

  assert(CredentialStore::writeForWorkspace(workspace, kInventatoryScanTokenCredential, "not-a-valid-token"));
  config = {};
  res = resolveWorkspaceScannerCredential(workspace, config);
  assert(res.status == WorkspaceScannerCredentialStatus::RequiresPairing);
  assert(!res.token.has_value());
  assert(CredentialStore::eraseForWorkspace(workspace, kInventatoryScanTokenCredential));

  filesystem::remove_all(testBase, cleanupError);
  assert(!cleanupError);
}

void testScannerCommitCountsChangesFromStoredParent() {
  // Calls completeDeviceSyncEvent() directly with an unsaved edit in the baseline, which the app
  // never does: runScannerEventStep() waits for the save first (ScannerEventWaitsForFailedSave).
  // This checks the storage layer on its own: a commit's change counts come from the stored
  // parent snapshot, not from the caller's in-memory baseline, so history keeps validating.
  const auto path = testTempRoot() / "inventatory-scanner-unsaved-edit-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);

  InventoryStore persisted;
  persisted.items().push_back(mergeTestItem("unsaved-a", "Edited part", 5));
  persisted.items().push_back(mergeTestItem("unsaved-b", "Scanned part", 5));
  ensureInventoryIdentifiers(persisted.items());
  assert(persisted.save(path));
  assert(ensureInventoryCommitHistory(path, persisted));

  InventoryStore live = persisted;
  assert(!inventoryHasChanges(persisted, live));
  live.items()[0].partName = "Edited but not saved";
  live.items()[0].quantity = 9;
  assert(inventoryHasChanges(persisted, live));

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "unsaved-sync";
  request.deviceId = "device-a";
  request.events = {{"unsaved-event", "inventory.adjust", persisted.items()[1].machineCode, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));

  auto candidate = live;
  DeviceQuantityRequest quantityRequest{"device-a", "unsaved-event", persisted.items()[1].machineCode, 1};
  const auto applied = applyDeviceQuantity(candidate, quantityRequest);
  assert(applied.ok);
  DeviceSyncResult result;
  result.resultId = "unsaved-event-result";
  result.eventId = "unsaved-event";
  result.deviceId = "device-a";
  result.status = "completed";
  result.existing = true;
  result.itemName = applied.item;
  result.requestedDelta = 1;
  result.appliedDelta = applied.appliedDelta;
  result.quantity = applied.quantity;
  result.message = "Quantity updated";
  assert(completeDeviceSyncEvent(candidate, path, result, &live));

  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));  // validates every commit's counts against its snapshots
  assert(commits.size() == 2);
  InventoryCommitDetail detail;
  assert(loadInventoryCommit(path, commits.front().id, detail));
  assert(detail.hasParent);
  assert(inventoryCommitDiff(detail.snapshot, candidate).empty());
  // The stored count is the items that differ from the parent: the scanned part and the edited one.
  unordered_set<string> changedItems;
  for (const auto& change : detail.changes) {
    if (change.entityType == "item") changedItems.insert(change.entityId);
  }
  assert(changedItems.size() == 2);
  assert(detail.commit.changedItemCount == changedItems.size());
  {
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string validationError;
    assert(validateInventoryDatabase(connection, &validationError));
  }

  // The inventory remains saveable afterwards and keeps validating.
  auto next = candidate;
  next.items()[1].quantity += 2;
  InventoryCommitDraft draft;
  draft.source = "manual";
  assert(next.saveWithCommit(path, candidate, draft));
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 3);

  // A save with no change must not leave an empty, non-checkpoint commit behind.
  InventoryCommit noOp;
  assert(next.saveWithCommit(path, persisted, draft, {}, nullptr, &noOp));
  assert(noOp.id.empty());
  assert(loadInventoryCommits(path, commits));
  assert(commits.size() == 3);

  filesystem::remove(path, cleanupError);
}

// Makes every SQLite COMMIT fail while it is alive, so a write transaction rolls back as it would
// on a full disk or a lost lock. Works for root too, unlike a read-only file.
// It swaps the process-wide sqliteApi() table and a global flag, so it assumes the tests run one
// at a time in one process, as the runner does today. If the suite ever runs tests on parallel
// threads, every COMMIT in the process would fail while one of these is alive: the injection then
// needs to be per connection or per thread, or these tests must keep running alone.
bool failSqliteCommits = false;

int execWithFailingCommit(sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                          char** error) {
  if (failSqliteCommits && sql != nullptr && string(sql) == "COMMIT") return SQLITE_BUSY;
  return ::sqlite3_exec(db, sql, callback, argument, error);
}

class FailingSqliteCommits final {
 public:
  FailingSqliteCommits() : previous_(sqliteApi().exec) {
    sqliteApi().exec = &execWithFailingCommit;
    failSqliteCommits = true;
  }
  ~FailingSqliteCommits() {
    failSqliteCommits = false;
    sqliteApi().exec = previous_;
  }
  FailingSqliteCommits(const FailingSqliteCommits&) = delete;
  FailingSqliteCommits& operator=(const FailingSqliteCommits&) = delete;

 private:
  decltype(&::sqlite3_exec) previous_;
};

// Two parts at 5 each, saved with history, and a scanner event "+1 for B" in the inbox.
struct FailedSaveScanFixture {
  filesystem::path path;
  InventoryStore saved;  // what InventorySaver::saved() points to
  InventoryStore live;   // what App::store_ holds
  InventoryCommitDraft retryDraft;  // what InventorySaver::retryDraft() returns after the failed save
  DeviceSyncRequest request;
};

FailedSaveScanFixture makeFailedSaveScanFixture(const string& name) {
  FailedSaveScanFixture fixture;
  fixture.path = testTempRoot() / (name + ".db");
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
  fixture.saved.items().push_back(mergeTestItem("part-a", "Part A", 5));
  fixture.saved.items().push_back(mergeTestItem("part-b", "Part B", 5));
  // Placed in racks as InventoryStore::load() and every App save leave it, so a diff against it
  // shows only the user's change.
  ensureInventoryIdentifiers(fixture.saved.items());
  reconcileRackAssignments(fixture.saved);
  assert(fixture.saved.save(fixture.path));
  assert(ensureInventoryCommitHistory(fixture.path, fixture.saved));
  fixture.live = fixture.saved;

  // The user sets A to 9 and the save fails. InventorySaver::save() runs this same step, leaves
  // the edit in the live inventory and keeps the draft for the retry.
  fixture.live.findById("part-a")->quantity = 9;
  {
    FailingSqliteCommits failing;
    InventoryCommitDraft draft;
    draft.source = "manual";
    const auto save = saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, draft);
    assert(!save.inventorySaved);
    assert(save.needsCommit);
    fixture.retryDraft = save.draft;
  }

  // The scanner then sends +1 for B; the background service puts it in the inbox.
  fixture.request.protocolVersion = 1;
  fixture.request.requestId = name + "-sync";
  fixture.request.deviceId = "device-a";
  fixture.request.events = {
      {name + "-event", "inventory.adjust", fixture.saved.findById("part-b")->machineCode, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(fixture.path, fixture.request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.pendingCount == 1);
  assert(deviceSyncResponseJson(response).find("\"pendingCount\":1") != string::npos);
  return fixture;
}

int diskQuantity(const filesystem::path& path, const string& itemId) {
  InventoryStore reopened;
  assert(reopened.load(path));
  const auto* item = reopened.findById(itemId);
  assert(item != nullptr);
  return item->quantity;
}

size_t commitCount(const filesystem::path& path) {
  vector<InventoryCommit> commits;
  assert(loadInventoryCommits(path, commits));  // also validates every stored count
  return commits.size();
}

const DeviceSyncEventRecord* findEventRecord(const vector<DeviceSyncEventRecord>& records, const string& eventId) {
  for (const auto& record : records) {
    if (record.event.eventId == eventId) return &record;
  }
  return nullptr;
}

void testScannerEventWaitsForFailedSave() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-after-failed-save");
  const auto& path = fixture.path;
  const string eventId = fixture.request.events.front().eventId;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;

  // 1. The edit is unsaved, so the step waits: nothing applied, nothing written, no follow-up.
  auto step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::WaitingForSave);
  assert(step.committed.items().empty());
  assert(step.followUp.itemId.empty());
  assert(!step.followUp.created);
  assert(step.followUp.digiKeyProductNumber.empty());
  assert(step.followUp.tmeSymbol.empty());
  assert(step.followUp.mouserPartNumber.empty());
  assert(retry.consecutiveFailures == 0);
  assert(!scannerRetryWaiting(retry, t0));
  assert(diskQuantity(path, "part-a") == 5);
  assert(diskQuantity(path, "part-b") == 5);
  assert(fixture.live.findById("part-a")->quantity == 9);
  assert(fixture.live.findById("part-b")->quantity == 5);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);
  assert(loadInventoryMovements(path).empty());
  assert(commitCount(path) == 1);
  // Unknown saved state (a failed load) waits the same way.
  assert(runScannerEventStep(path, fixture.live, nullptr, retry, t0, 1).outcome == ScannerEventOutcome::WaitingForSave);

  // 2. R retries the save with the kept draft and it succeeds; what is on disk is then the live
  //    inventory.
  {
    const auto save = saveInventoryChanges(path, fixture.live, fixture.saved, true, fixture.retryDraft);
    assert(save.inventorySaved);
    assert(save.needsCommit);
    fixture.saved = fixture.live;
  }
  assert(diskQuantity(path, "part-a") == 9);
  assert(diskQuantity(path, "part-b") == 5);
  assert(commitCount(path) == 2);

  // 3. The scanner commit fails once: all of it rolls back, the event stays pending and the
  //    step backs off for 2 s.
  {
    FailingSqliteCommits failing;
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  }
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(step.committed.items().empty());
  assert(step.followUp.itemId.empty());
  assert(retry.consecutiveFailures == 1);
  assert(retry.workspaceGeneration == 1);
  assert(scannerRetryWaiting(retry, t0 + chrono::milliseconds(1999)));
  assert(!scannerRetryWaiting(retry, t0 + chrono::seconds(2)));
  assert(diskQuantity(path, "part-a") == 9);
  assert(diskQuantity(path, "part-b") == 5);
  assert(loadPendingDeviceSyncEvents(path, 8).size() == 1);
  assert(commitCount(path) == 2);
  {
    const auto movements = loadInventoryMovements(path);
    assert(movements.size() == 1);
    assert(movements.front().source == "manual");
  }

  // 4. The retry after the back-off commits: 9/6 on disk, in memory and in every record.
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(retry.consecutiveFailures == 0);
  assert(!scannerRetryWaiting(retry, t0 + chrono::seconds(2)));
  assert(step.result.status == "completed");
  assert(step.result.eventId == eventId);
  assert(step.result.requestedDelta == 1);
  assert(step.result.appliedDelta == 1);
  assert(step.result.quantity == 6);
  assert(step.followUp.itemId == "part-b");
  assert(!step.followUp.created);
  assert(step.followUp.digiKeyProductNumber.empty());
  assert(step.followUp.tmeSymbol.empty());
  assert(step.followUp.mouserPartNumber.empty());
  fixture.live = step.committed;
  fixture.saved = fixture.live;
  assert(fixture.live.findById("part-a")->quantity == 9);
  assert(fixture.live.findById("part-b")->quantity == 6);
  assert(diskQuantity(path, "part-a") == 9);
  assert(diskQuantity(path, "part-b") == 6);
  assert(loadPendingDeviceSyncEvents(path, 8).empty());
  {
    const auto records = loadDeviceSyncEventRecords(path);
    const auto* record = findEventRecord(records, eventId);
    assert(record != nullptr);
    assert(record->state == "completed");
    assert(record->resultStatus == "completed");
  }
  {
    const auto movements = loadInventoryMovements(path);  // newest first
    assert(movements.size() == 2);
    assert(movements[0].itemId == "part-b");
    assert(movements[0].source == "scanner");
    assert(movements[0].reference == eventId);
    assert(movements[0].quantityBefore == 5);
    assert(movements[0].delta == 1);
    assert(movements[0].quantityAfter == 6);
    assert(movements[1].itemId == "part-a");
    assert(movements[1].source == "manual");
    assert(movements[1].quantityBefore == 5);
    assert(movements[1].delta == 4);
    assert(movements[1].quantityAfter == 9);
  }
  {
    vector<InventoryCommit> commits;  // newest first
    assert(loadInventoryCommits(path, commits));
    assert(commits.size() == 3);
    assert(commits[0].source == "scanner");
    assert(commits[0].reference == eventId);
    assert(commits[0].changedItemCount == 1);
    assert(commits[0].changedRackCount == 0);  // only B
    assert(commits[1].source == "manual");
    assert(commits[1].changedItemCount == 1);    // only A
    InventoryCommitDetail detail;
    assert(loadInventoryCommit(path, commits[0].id, detail));
    assert(inventoryCommitDiff(detail.snapshot, fixture.live).empty());
    SqliteConnection connection;
    assert(openDatabaseReadOnly(path, connection));
    string validationError;
    assert(validateInventoryDatabase(connection, &validationError));
  }

  // 5. The scanner sends the same event again (its acknowledgement was lost): B stays at 6.
  {
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(path, fixture.request, response, error));
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(3), 1);
    assert(step.outcome == ScannerEventOutcome::NothingPending);
    assert(diskQuantity(path, "part-a") == 9);
    assert(diskQuantity(path, "part-b") == 6);
    assert(loadInventoryMovements(path).size() == 2);
    assert(commitCount(path) == 3);
  }
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

void testScannerEventDiscardedEditKeepsScan() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-after-discarded-edit");
  const auto& path = fixture.path;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  assert(runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1).outcome ==
         ScannerEventOutcome::WaitingForSave);

  // The user exits with D (discard). The next start loads the inventory from disk.
  InventoryStore reopened;
  assert(reopened.load(path));
  fixture.live = reopened;
  fixture.saved = reopened;
  const auto step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(diskQuantity(path, "part-a") == 5);
  assert(diskQuantity(path, "part-b") == 6);
  assert(step.committed.findById("part-a")->quantity == 5);
  assert(step.committed.findById("part-b")->quantity == 6);
  const auto movements = loadInventoryMovements(path);
  assert(movements.size() == 1);
  assert(movements.front().itemId == "part-b");
  assert(movements.front().source == "scanner");
  assert(commitCount(path) == 2);
  assert(loadPendingDeviceSyncEvents(path, 8).empty());
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

// The foreground's timing around a failed commit: the retry runs when the 2 s back-off ends, not
// at the next 5 s poll, and the 5 s poll still catches events nobody announced.
void testScannerRetryRunsWhenBackOffEnds() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-retry-timing");
  const auto& path = fixture.path;
  fixture.live = fixture.saved;  // no unsaved edit, so the event may be applied
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  atomic<bool> hint{true};  // App starts with the hint set
  chrono::steady_clock::time_point lastPoll{};

  assert(scannerStepDue(retry, 1, hint, lastPoll, t0));
  assert(!hint.load());
  assert(lastPoll == t0);
  ScannerEventStep step;
  {
    FailingSqliteCommits failing;
    step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0, 1);
  }
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  scannerStepFinished(step.outcome, hint);
  assert(hint.load());

  // During the back-off nothing runs and the hint is kept for the retry.
  assert(!scannerStepDue(retry, 1, hint, lastPoll, t0 + chrono::milliseconds(1999)));
  assert(hint.load());
  assert(lastPoll == t0);
  // A back-off left over from another workspace does not hold this one.
  {
    atomic<bool> otherHint{true};
    auto otherPoll = t0;
    assert(scannerStepDue(retry, 2, otherHint, otherPoll, t0 + chrono::milliseconds(1)));
    // Nor does it hold while no workspace is open (generation 0 never matches).
    otherHint.store(true);
    assert(scannerStepDue(retry, 0, otherHint, otherPoll, t0 + chrono::milliseconds(2)));
    assert(!scannerRetryInWorkspace(retry, 0));
    assert(scannerRetryInWorkspace(retry, 1));
  }
  // At 2 s the retry runs, 3 s before the safety poll would, and commits.
  assert(scannerStepDue(retry, 1, hint, lastPoll, t0 + chrono::seconds(2)));
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(diskQuantity(path, "part-b") == 6);
  fixture.live = step.committed;
  fixture.saved = fixture.live;
  scannerStepFinished(step.outcome, hint);
  assert(hint.load());  // keep draining until the inbox is empty

  const auto t1 = t0 + chrono::seconds(2);
  assert(scannerStepDue(retry, 1, hint, lastPoll, t1));
  step = runScannerEventStep(path, fixture.live, &fixture.saved, retry, t1, 1);
  assert(step.outcome == ScannerEventOutcome::NothingPending);
  scannerStepFinished(step.outcome, hint);
  assert(!hint.load());
  // With no hint, the next look is the 5 s safety poll.
  assert(!scannerStepDue(retry, 1, hint, lastPoll, t1 + chrono::milliseconds(4999)));
  assert(scannerStepDue(retry, 1, hint, lastPoll, t1 + chrono::seconds(5)));
  // The outcomes that leave nothing to retry soon do not set the hint.
  scannerStepFinished(ScannerEventOutcome::WaitingForSave, hint);
  scannerStepFinished(ScannerEventOutcome::MissingDevice, hint);
  assert(!hint.load());
}

// Failures in one workspace must not lengthen the first retry in the next one.
void testScannerRetryDelayRestartsInNewWorkspace() {
  auto fixture = makeFailedSaveScanFixture("inventatory-scan-retry-workspace");
  fixture.live = fixture.saved;
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;
  FailingSqliteCommits failing;

  auto step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t0, 1);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.consecutiveFailures == 1);
  assert(retry.retryAfter == t0 + chrono::seconds(2));
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t0 + chrono::seconds(2), 1);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.consecutiveFailures == 2);
  assert(retry.retryAfter == t0 + chrono::seconds(6));

  // The user switches workspace; the first failure there waits 2 s, not 8 s.
  const auto t1 = t0 + chrono::seconds(3);
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t1, 2);
  assert(step.outcome == ScannerEventOutcome::CommitFailed);
  assert(retry.workspaceGeneration == 2);
  assert(retry.consecutiveFailures == 1);
  assert(retry.retryAfter == t1 + chrono::seconds(2));
  // Further failures in the new workspace still grow.
  step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, t1 + chrono::seconds(2), 2);
  assert(retry.consecutiveFailures == 2);
  assert(retry.retryAfter == t1 + chrono::seconds(6));
}

// Planning leaves the live inventory unchanged. A refused event also leaves the candidate
// unchanged and gives the scanner a reason for the failure.
void testScannerEventPlanWritesNothing() {
  InventoryStore live;
  live.items().push_back(mergeTestItem("part-a", "Part A", 5));
  ensureInventoryIdentifiers(live.items());
  const auto before = live;
  const auto code = live.findById("part-a")->machineCode;

  const DeviceSyncEvent adjust{"plan-adjust", "inventory.adjust", code, -2, "device-a"};
  auto plan = planScannerEvent(adjust, live);
  assert(inventoryCommitDiff(before, live).empty());
  assert(plan.candidate.findById("part-a")->quantity == 3);
  assert(plan.result.status == "completed");
  assert(plan.result.eventId == "plan-adjust");
  assert(!plan.result.resultId.empty());
  assert(plan.result.deviceId == "device-a");
  assert(plan.result.requestedDelta == -2);
  assert(plan.result.appliedDelta == -2);
  assert(plan.result.quantity == 3);
  assert(plan.followUp.itemId == "part-a");
  assert(!plan.followUp.created);

  const DeviceSyncEvent receive{"plan-receive", "inventory.receive", code, 4, "device-a"};
  plan = planScannerEvent(receive, live);
  assert(inventoryCommitDiff(before, live).empty());
  assert(plan.candidate.findById("part-a")->quantity == 9);
  assert(plan.result.status == "completed");
  assert(plan.result.existing);
  assert(plan.result.appliedDelta == 4);

  // Refused events: the candidate is `live` and the scanner gets a reason.
  // A numeric machine code no part carries.
  const string unusedCode = code == "999999999999" ? "999999999998" : "999999999999";
  const DeviceSyncEvent unknown{"plan-unknown", "inventory.adjust", unusedCode, 1, "device-a"};
  const DeviceSyncEvent zeroReceive{"plan-zero", "inventory.receive", code, 0, "device-a"};
  const DeviceSyncEvent unsupported{"plan-other", "inventory.delete", code, 1, "device-a"};
  for (const auto* event : {&unknown, &zeroReceive, &unsupported}) {
    plan = planScannerEvent(*event, live);
    assert(plan.result.status == "failed");
    assert(!plan.result.code.empty());
    assert(!plan.result.message.empty());
    assert(inventoryCommitDiff(live, plan.candidate).empty());
    assert(plan.followUp.itemId.empty());
  }
  assert(planScannerEvent(unknown, live).result.code == "unknown_item");
  assert(planScannerEvent(zeroReceive, live).result.code == "invalid_quantity");
  assert(planScannerEvent(unsupported, live).result.code == "unsupported_event");
  assert(inventoryCommitDiff(before, live).empty());
}

// A failed inventory write followed by R records the change once, and pressing R again after the
// inventory is on disk (say, only printer settings failed) records nothing more.
void testInventorySaveRetryRecordsChangeOnce() {
  auto fixture = makeFailedSaveScanFixture("inventatory-save-retry-once");
  const auto& path = fixture.path;
  // The failed save wrote nothing and kept a draft with its message filled in.
  assert(diskQuantity(path, "part-a") == 5);
  assert(loadInventoryMovements(path).empty());
  assert(commitCount(path) == 1);
  assert(fixture.retryDraft.source == "manual");
  assert(!fixture.retryDraft.message.empty());

  // A second failure changes nothing either.
  {
    FailingSqliteCommits failing;
    const auto save = saveInventoryChanges(path, fixture.live, fixture.saved, true, fixture.retryDraft);
    assert(!save.inventorySaved);
    assert(save.needsCommit);
    assert(save.draft.message == fixture.retryDraft.message);
  }
  assert(diskQuantity(path, "part-a") == 5);
  assert(loadInventoryMovements(path).empty());
  assert(commitCount(path) == 1);

  // The retry succeeds: one movement and one commit for A, 5 -> 9.
  auto save = saveInventoryChanges(path, fixture.live, fixture.saved, true, fixture.retryDraft);
  assert(save.inventorySaved);
  assert(save.needsCommit);
  fixture.saved = fixture.live;
  assert(diskQuantity(path, "part-a") == 9);
  assert(commitCount(path) == 2);
  {
    const auto movements = loadInventoryMovements(path);
    assert(movements.size() == 1);
    assert(movements.front().itemId == "part-a");
    assert(movements.front().delta == 4);
    assert(movements.front().source == "manual");
  }

  // R again, as after a later settings failure: the App has cleared the draft and saves "manual".
  InventoryCommitDraft manual;
  manual.source = "manual";
  save = saveInventoryChanges(path, fixture.live, fixture.saved, true, manual);
  assert(save.inventorySaved);
  assert(!save.needsCommit);
  assert(diskQuantity(path, "part-a") == 9);
  assert(loadInventoryMovements(path).size() == 1);
  assert(commitCount(path) == 2);

  // With the previous state unknown nothing is diffed: no movement, and no commit without a
  // checkpoint.
  save = saveInventoryChanges(path, fixture.live, InventoryStore{}, false, manual);
  assert(save.inventorySaved);
  assert(!save.needsCommit);
  assert(loadInventoryMovements(path).size() == 1);
  assert(commitCount(path) == 2);
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

void testInventoryLockAndRecovery() {
  auto fixture = makeFailedSaveScanFixture("inventory-lock-retry");
  assert(fixture.saved.load(fixture.path));
  auto stale = fixture.saved;
  {
    SqliteConnection other;
    assert(openDatabase(fixture.path, other));
    assert(execSql(other, "BEGIN IMMEDIATE"));
    auto blocked = saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, fixture.retryDraft);
    assert(!blocked.inventorySaved);
    assert(blocked.failure == InventoryWriteFailure::Busy);
    assert(execSql(other, "ROLLBACK"));
  }
  assert(saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, fixture.retryDraft).inventorySaved);
  auto changed = stale;
  changed.findById("part-b")->quantity = 8;
  assert(saveInventoryChanges(fixture.path, changed, stale, true, {}).failure == InventoryWriteFailure::Conflict);
  fixture.saved = fixture.live;
  ScannerRetryState retry;
  auto step = runScannerEventStep(fixture.path, fixture.live, &fixture.saved, retry, chrono::steady_clock::now(), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(diskQuantity(fixture.path, "part-a") == 9);
  assert(diskQuantity(fixture.path, "part-b") == 6);
  assert(loadInventoryMovements(fixture.path).size() == 2);
  DeviceSyncResponse reply;
  string error;
  fixture.request.events.clear();
  assert(acceptDeviceSyncEvents(fixture.path, fixture.request, reply, error));
  assert(reply.pendingCount == 1);
  assert(reply.results.size() == 1);
  fixture.request.resultAcks = {reply.results.front().resultId};
  assert(acceptDeviceSyncEvents(fixture.path, fixture.request, reply, error));
  assert(reply.pendingCount == 0);
  assert(reply.results.empty());
  filesystem::remove(fixture.path);
}

void testInventoryFullDiskRetry() {
  auto fixture = makeFailedSaveScanFixture("inventory-full-retry");
  assert(fixture.saved.load(fixture.path));
  // Limit only the next connection to its current page count. This triggers a real
  // SQLITE_FULL on growth without consuming space outside the test database.
  const auto original = sqliteApi().exec;
  sqliteApi().exec = [](sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                        char** error) {
    if (string(sql) == "BEGIN IMMEDIATE TRANSACTION") {
      assert(sqlite3_exec(db, "PRAGMA max_page_count=1", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    return sqlite3_exec(db, sql, callback, argument, error);
  };
  fixture.live.findById("part-a")->notes.assign(16000, 'a');
  const auto blocked = saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, fixture.retryDraft);
  sqliteApi().exec = original;
  assert(!blocked.inventorySaved);
  assert(blocked.failure == InventoryWriteFailure::Full);
  assert(diskQuantity(fixture.path, "part-a") == 5);
  assert(loadInventoryMovements(fixture.path).empty());
  assert(saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, fixture.retryDraft).inventorySaved);
  assert(diskQuantity(fixture.path, "part-a") == 9);
  assert(loadInventoryMovements(fixture.path).size() == 1);
  filesystem::remove(fixture.path);
}

void testBuildSavesStockAndProjectTogether() {
  auto fixture = makeFailedSaveScanFixture("build-one-save");
  assert(fixture.saved.load(fixture.path));
  BomProject project;
  project.id = "board";
  project.name = "Board";
  assert(saveBomProjects(fixture.path, {project}, {project.id}));
  const auto lastBuilt = [&] {
    vector<BomProject> projects;
    assert(loadBomProjects(fixture.path, projects));
    assert(projects.size() == 1U);
    return projects.front().lastBuilt;
  };
  auto draft = fixture.retryDraft;
  draft.source = "bom_build";
  draft.reference = draft.builtProjectId = project.id;
  draft.builtAt = 1710000200;

  // The write fails after the stock rows are in place: neither half may stay.
  const auto original = sqliteApi().prepare_v2;
  sqliteApi().prepare_v2 = [](sqlite3* db, const char* sql, int bytes, sqlite3_stmt** statement, const char** tail) {
    if (string(sql).rfind("UPDATE inventatory_bom_projects", 0) == 0) return SQLITE_IOERR;
    return sqlite3_prepare_v2(db, sql, bytes, statement, tail);
  };
  const auto failed = saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, draft);
  sqliteApi().prepare_v2 = original;
  assert(!failed.inventorySaved);
  assert(diskQuantity(fixture.path, "part-a") == 5);
  assert(loadInventoryMovements(fixture.path).empty());
  assert(lastBuilt() == 0);

  // The retry writes both once.
  assert(saveInventoryChanges(fixture.path, fixture.live, fixture.saved, true, draft).inventorySaved);
  assert(diskQuantity(fixture.path, "part-a") == 9);
  assert(loadInventoryMovements(fixture.path).size() == 1);
  assert(lastBuilt() == draft.builtAt);
  filesystem::remove(fixture.path);
}

// Two saved parts at 5 each, with the saver as it is right after the workspace opened.
struct OpenWorkspaceFixture {
  filesystem::path path;
  InventoryStore live;
  InventorySaver saver;
};

OpenWorkspaceFixture makeOpenWorkspaceFixture(const string& name) {
  OpenWorkspaceFixture fixture;
  fixture.path = testTempRoot() / (name + ".db");
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
  InventoryStore created;
  created.items().push_back(mergeTestItem("part-a", "Part A", 5));
  created.items().push_back(mergeTestItem("part-b", "Part B", 5));
  ensureInventoryIdentifiers(created.items());
  reconcileRackAssignments(created);
  assert(created.save(fixture.path));
  assert(ensureInventoryCommitHistory(fixture.path, created));
  assert(fixture.live.load(fixture.path));
  fixture.saver.markSaved(fixture.live);
  return fixture;
}

// Another program holds the database for as long as `whileLocked` runs.
template <typename Work>
void withLockedDatabase(const filesystem::path& path, Work whileLocked) {
  SqliteConnection other;
  assert(openDatabase(path, other));
  assert(execSql(other, "BEGIN IMMEDIATE"));
  whileLocked();
  assert(execSql(other, "ROLLBACK"));
}

InventoryCommitDraft draftFrom(const string& source) {
  InventoryCommitDraft draft;
  draft.source = source;
  return draft;
}

// An edit whose save fails waits, is retried by the timer, and leaves nothing behind once it is on disk.
void testInventorySaverRetriesAnEdit() {
  using Status = InventorySaveStatus;
  auto fixture = makeOpenWorkspaceFixture("inventory-saver-retry");
  auto& [path, live, saver] = fixture;
  const auto start = chrono::steady_clock::now();
  const auto after = [&](int seconds) { return start + chrono::seconds(seconds); };
  assert(!saver.waiting());
  assert(!saver.hasUnsavedEdits(live));
  assert(saver.status() == Status::Quiet);

  live.findById("part-a")->quantity = 9;
  assert(saver.hasUnsavedEdits(live));
  assert(!saver.waiting());
  string message;
  withLockedDatabase(path, [&, &live = live, &saver = saver, &path = path] {
    assert(!saver.save(path, live, {}, start).inventorySaved);
    assert(saver.waiting());
    assert(saver.hasUnsavedEdits(live));
    assert(saver.status() == Status::Unsaved);
    assert(saver.saved()->findById("part-a")->quantity == 5);
    message = saver.retryDraft().message;
    assert(saver.retryDraft().source == "manual");
    assert(!message.empty());
    assert(!saver.retryDue(start));
    assert(saver.retryDue(after(1)));
    assert(!saver.save(path, live, saver.retryDraft(), after(1)).inventorySaved);
    assert(saver.status() == Status::Delayed);
    assert(!saver.retryDue(after(2)));
    assert(saver.retryDue(after(3)));
    assert(!saver.save(path, live, saver.retryDraft(), after(30)).inventorySaved);
    assert(saver.status() == Status::GaveUp);
    assert(!saver.retryDue(after(3600)));
    assert(saver.waiting());
  });
  saver.holdScans();
  assert(saver.scansHeld());
  assert(saver.retryDraft().message == message);

  const auto step = saver.save(path, live, saver.retryDraft(), after(40));
  assert(step.inventorySaved);
  assert(step.needsCommit);
  assert(!saver.waiting());
  assert(!saver.hasUnsavedEdits(live));
  assert(!saver.scansHeld());
  assert(saver.status() == Status::Quiet);
  assert(!saver.retryDue(after(3600)));
  assert(diskQuantity(path, "part-a") == 9);
  assert(loadInventoryMovements(path).size() == 1);
  // R once more has nothing to write.
  assert(!saver.save(path, live, saver.retryDraft(), after(41)).needsCommit);
  assert(commitCount(path) == 2);

  // A full disk may clear by itself too.
  const auto original = sqliteApi().exec;
  sqliteApi().exec = [](sqlite3* db, const char* sql, int (*callback)(void*, int, char**, char**), void* argument,
                        char** error) {
    if (string(sql) == "BEGIN IMMEDIATE TRANSACTION") {
      assert(sqlite3_exec(db, "PRAGMA max_page_count=1", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    return sqlite3_exec(db, sql, callback, argument, error);
  };
  live.findById("part-a")->notes.assign(16000, 'a');
  const auto full = saver.save(path, live, {}, start);
  sqliteApi().exec = original;
  assert(full.failure == InventoryWriteFailure::Full);
  assert(saver.status() == Status::Unsaved);
  assert(saver.retryDue(after(1)));
  filesystem::remove(path);
}

// Only an ordinary edit is retried by the timer, and any other failure stops a timer that runs. A
// database someone else has changed is not written.
void testInventorySaverStopsWhenRetryingCannotHelp() {
  using Status = InventorySaveStatus;
  auto fixture = makeOpenWorkspaceFixture("inventory-saver-stops");
  auto& [path, live, saver] = fixture;
  const auto now = chrono::steady_clock::now();
  const auto later = now + chrono::minutes(1);
  const auto failWhileLocked = [&, &live = live, &saver = saver, &path = path](const InventoryCommitDraft& draft) {
    withLockedDatabase(path, [&] { assert(!saver.save(path, live, draft, now).inventorySaved); });
    assert(saver.waiting());
  };
  live.findById("part-a")->quantity = 9;
  failWhileLocked({});
  assert(saver.status() == Status::Unsaved);
  assert(saver.retryDue(later));
  failWhileLocked(draftFrom("stocktake"));
  assert(saver.status() == Status::Quiet);
  assert(!saver.retryDue(later));
  assert(saver.retryDraft().source == "stocktake");

  // Another program saves its own change while the timer runs.
  failWhileLocked({});
  assert(saver.retryDue(later));
  const auto original = path.string() + ".original";
  filesystem::copy_file(path, original, filesystem::copy_options::overwrite_existing);
  InventoryStore other;
  assert(other.load(path));
  auto otherEdited = other;
  otherEdited.findById("part-b")->quantity = 8;
  assert(saveInventoryChanges(path, otherEdited, other, true, {}).inventorySaved);
  assert(saver.save(path, live, saver.retryDraft(), now).failure == InventoryWriteFailure::Conflict);
  assert(saver.status() == Status::Conflict);
  assert(saver.waiting());
  assert(!saver.retryDue(later));
  assert(diskQuantity(path, "part-a") == 5);
  assert(diskQuantity(path, "part-b") == 8);

  // With the right file back, R saves the edit and the warning goes.
  filesystem::copy_file(original, path, filesystem::copy_options::overwrite_existing);
  assert(saver.save(path, live, saver.retryDraft(), now).inventorySaved);
  assert(saver.status() == Status::Quiet);
  assert(!saver.waiting());
  assert(diskQuantity(path, "part-a") == 9);
  filesystem::remove(original);
  filesystem::remove(path);
}

// Nothing is known about the file: right after another workspace opened, or when the first save of
// a new or repaired one failed. The edit still waits, but only the user retries it.
void testInventorySaverStartsOver() {
  auto fixture = makeOpenWorkspaceFixture("inventory-saver-reset");
  auto& [path, live, saver] = fixture;
  const auto now = chrono::steady_clock::now();
  live.findById("part-a")->quantity = 9;
  const auto fail = [&, &live = live, &saver = saver, &path = path] {
    FailingSqliteCommits failing;
    assert(!saver.save(path, live, {}, now).inventorySaved);
    assert(saver.waiting());
  };
  fail();
  saver.reset();
  assert(!saver.waiting());
  assert(saver.saved() == nullptr);
  assert(!saver.hasUnsavedEdits(live));
  fail();
  assert(saver.status() == InventorySaveStatus::Quiet);
  assert(!saver.retryDue(now + chrono::minutes(1)));
  assert(saver.save(path, live, saver.retryDraft(), now).inventorySaved);
  assert(!saver.waiting());
  assert(saver.saved() != nullptr);
  assert(diskQuantity(path, "part-a") == 9);
  filesystem::remove(path);
}

// A stocktake or an import that could not be saved is discarded: nothing of it is left to save, and
// an older edit that waited before it waits again. Once a save has worked it is too late.
void testInventorySaverTakesAChangeBack() {
  auto fixture = makeOpenWorkspaceFixture("inventory-saver-take-back");
  auto& [path, live, saver] = fixture;
  const auto now = chrono::steady_clock::now();
  const auto saveFails = [&, &live = live, &saver = saver, &path = path](const InventoryCommitDraft& draft) {
    withLockedDatabase(path, [&] { assert(!saver.save(path, live, draft, now).inventorySaved); });
    assert(saver.waiting());
  };
  auto before = saver.before(live);
  live.findById("part-b")->quantity = 7;
  saveFails(draftFrom("stocktake"));
  assert(!saver.retryDue(now + chrono::seconds(1)));
  assert(saver.takeBack(before, live, now));
  assert(live.findById("part-b")->quantity == 5);
  assert(!saver.waiting());
  assert(!saver.hasUnsavedEdits(live));
  assert(!saver.save(path, live, saver.retryDraft(), now).needsCommit);
  assert(commitCount(path) == 1);

  // An older edit waits, and an import fails on top of a failed stocktake. Both are discarded.
  live.findById("part-a")->quantity = 9;
  saveFails({});
  const auto beforeStocktake = saver.before(live);
  live.findById("part-b")->quantity = 7;
  saveFails(draftFrom("stocktake"));
  const auto beforeImport = saver.before(live);
  live.findById("part-b")->quantity = 107;
  saveFails(draftFrom("import"));
  assert(saver.takeBack(beforeImport, live, now));
  assert(live.findById("part-b")->quantity == 7);
  assert(saver.retryDraft().source == "stocktake");
  assert(!saver.retryDue(now + chrono::seconds(1)));
  assert(saver.takeBack(beforeStocktake, live, now));
  assert(live.findById("part-b")->quantity == 5);
  assert(saver.retryDraft().source == "manual");
  assert(saver.status() == InventorySaveStatus::Unsaved);
  assert(saver.retryDue(now + chrono::seconds(1)));
  assert(saver.save(path, live, saver.retryDraft(), now).inventorySaved);
  assert(diskQuantity(path, "part-a") == 9);
  assert(diskQuantity(path, "part-b") == 5);
  assert(commitCount(path) == 2);

  // R saves the stocktake, and a scan changes the stock after it. A later failure does not make the
  // stocktake unsaved again.
  before = saver.before(live);
  live.findById("part-b")->quantity = 7;
  saveFails(draftFrom("stocktake"));
  assert(saver.save(path, live, saver.retryDraft(), now).inventorySaved);
  live.findById("part-b")->quantity = 8;
  saveFails({});
  assert(!saver.canTakeBack(before));
  assert(!saver.takeBack(before, live, now));
  assert(live.findById("part-b")->quantity == 8);
  assert(saver.waiting());

  // Nor does another workspace.
  before = saver.before(live);
  saver.reset();
  assert(!saver.takeBack(before, live, now));
  filesystem::remove(path);
}

// S failed and is pressed again: only what was counted anew goes in, and a scan is not overwritten.
void testStocktakeCountsGoInOnce() {
  InventoryStore store;
  for (const auto* id : {"part-a", "part-b", "part-c"}) store.items().push_back(mergeTestItem(id, id, 5));
  StocktakeCounts counts = {{"part-a", {5, 5}}, {"part-b", {7, 5}}};
  assert(applyStocktakeCounts(counts, store, 100) == 1);
  assert(store.findById("part-b")->quantity == 7);
  assert(store.findById("part-b")->lastUpdated == 100);
  assert(store.findById("part-a")->quantity == 5);
  assert(store.findById("part-c")->quantity == 5);

  store.findById("part-b")->quantity = 8;  // the first save worked after all, then a scan added one
  assert(applyStocktakeCounts(counts, store, 200) == 0);
  assert(store.findById("part-b")->quantity == 8);
  counts["part-a"] = {9, 5};
  assert(applyStocktakeCounts(counts, store, 300) == 1);
  assert(store.findById("part-a")->quantity == 9);
  assert(store.findById("part-b")->quantity == 8);
}

// A build that still waits keeps its "Last built" mark when a later edit saves it. An undo drops it.
void testInventorySaverKeepsTheBuildMark() {
  auto fixture = makeOpenWorkspaceFixture("inventory-saver-build");
  auto& [path, live, saver] = fixture;
  const auto now = chrono::steady_clock::now();
  BomProject project;
  project.id = project.name = "board";
  assert(saveBomProjects(path, {project}, {project.id}));
  auto build = draftFrom("bom_build");
  build.reference = build.builtProjectId = project.id;
  build.builtAt = 1710000200;
  live.findById("part-a")->quantity = 4;
  withLockedDatabase(path, [&, &live = live, &saver = saver, &path = path] {
    assert(!saver.save(path, live, build, now).inventorySaved);
    assert(!saver.save(path, live, draftFrom("undo"), now).inventorySaved);
    assert(saver.retryDraft().builtProjectId.empty());
    assert(!saver.save(path, live, build, now).inventorySaved);
  });
  live.findById("part-b")->quantity = 6;
  const auto step = saver.save(path, live, {}, now);
  assert(step.inventorySaved);
  assert(step.draft.source == "manual");
  assert(step.draft.builtProjectId == project.id);
  vector<BomProject> projects;
  assert(loadBomProjects(path, projects));
  assert(projects.size() == 1U);
  assert(projects.front().lastBuilt == build.builtAt);
  assert(diskQuantity(path, "part-a") == 4);
  assert(diskQuantity(path, "part-b") == 6);
  filesystem::remove(path);
}

void testInventoryRetryDeadline() {
  InventoryRetry retry;
  const auto start = chrono::steady_clock::now();
  retry.failed(start);
  for (int seconds : {1, 3, 7, 15, 30}) {
    const auto due = start + chrono::seconds(seconds);
    assert(!retry.due(due - chrono::milliseconds(1)));
    assert(retry.due(due));
    retry.failed(due);
  }
  assert(retry.exhausted());
  assert(!retry.due(start + chrono::seconds(60)));
  retry = {};
  assert(!retry.due(start + chrono::minutes(2)));
}

void testInventoryReplacementDuringRetry() {
  auto fixture = makeFailedSaveScanFixture("inventory-stale-retry");
  auto& path = fixture.path;
  assert(fixture.saved.load(path));
  const auto original = path.string() + ".original";
  error_code ec;
  filesystem::remove(original, ec);
  filesystem::rename(path, original);
  InventoryStore replacement;
  replacement.items().push_back(mergeTestItem("replacement", "Replacement", 42));
  assert(replacement.save(path));
  assert(ensureInventoryCommitHistory(path, replacement));
  auto clean = fixture.saved;
  assert(saveInventoryChanges(path, clean, fixture.saved, true, {}).inventorySaved);
  assert(diskQuantity(path, "replacement") == 42);
  const auto save = saveInventoryChanges(path, fixture.live, fixture.saved, true, fixture.retryDraft);
  assert(!save.inventorySaved);
  assert(save.failure == InventoryWriteFailure::Conflict);
  assert(fixture.live.findById("part-a")->quantity == 9);
  assert(diskQuantity(path, "replacement") == 42);
  assert(diskQuantity(original, "part-a") == 5);
  filesystem::remove(path);
  filesystem::remove(original);
}

void testScannerReceiveResultsAndLookups() {
  const auto path = testTempRoot() / "inventatory-scan-receive-results.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore saved;
  saved.items().push_back(mergeTestItem("known-part", "Known part", 3));
  ensureInventoryIdentifiers(saved.items());
  assert(saved.save(path));
  assert(ensureInventoryCommitHistory(path, saved));
  auto live = saved;

  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "receive-sync";
  request.deviceId = "device-a";
  request.events = {{"receive-new", "inventory.receive", digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000"), 2, ""},
                    {"receive-known", "inventory.receive", saved.items()[0].machineCode, 4, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto t0 = chrono::steady_clock::time_point{} + chrono::hours(1);
  ScannerRetryState retry;

  // A new bag creates a provisional item and a lookup. Neither may escape a failed commit.
  {
    FailingSqliteCommits failing;
    const auto failed = runScannerEventStep(path, live, &saved, retry, t0, 1);
    assert(failed.outcome == ScannerEventOutcome::CommitFailed);
    assert(failed.committed.items().empty());
    assert(!failed.followUp.created);
    assert(failed.followUp.itemId.empty());
    assert(failed.followUp.digiKeyProductNumber.empty());
    assert(failed.followUp.tmeSymbol.empty());
    assert(failed.followUp.mouserPartNumber.empty());
  }
  assert(loadPendingDeviceSyncEvents(path, 2).size() == 2);
  assert(loadInventoryMovements(path).empty());
  assert(commitCount(path) == 1);

  // Only the successful retry supplies an item ID for the lookup and automatic label.
  const auto retryAt = retry.retryAfter;
  auto step = runScannerEventStep(path, live, &saved, retry, retryAt, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(step.result.status == "completed");
  assert(step.result.code.empty());
  assert(step.result.message == "New item received");
  assert(!step.result.existing);
  assert(step.result.quantity == 2);
  assert(step.result.appliedDelta == 2);
  assert(step.followUp.created);
  assert(!step.followUp.itemId.empty());
  assert(step.followUp.digiKeyProductNumber == "445-15749-1-ND");
  assert(step.followUp.tmeSymbol.empty());
  assert(step.followUp.mouserPartNumber.empty());
  live = step.committed;
  saved = live;
  assert(live.findById(step.followUp.itemId) != nullptr);

  // A known part: updated, no lookup.
  step = runScannerEventStep(path, live, &saved, retry, retryAt, 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(step.result.status == "completed");
  assert(step.result.code.empty());
  assert(step.result.message == "Existing item updated");
  assert(step.result.existing);
  assert(step.result.quantity == 7);
  assert(step.followUp.itemId == "known-part");
  assert(!step.followUp.created);
  assert(step.followUp.digiKeyProductNumber.empty());
  assert(diskQuantity(path, "known-part") == 7);
  filesystem::remove(path, cleanupError);
}

void testPendingDeviceEventsKeepArrivalOrder() {
  const auto path = testTempRoot() / "inventatory-pending-event-order-test.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  InventoryStore store;
  store.items().push_back(mergeTestItem("order-a", "Ordered part", 5));
  ensureInventoryIdentifiers(store.items());
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));

  // Events sharing a second keep arrival order, even when their ids sort differently.
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "order-sync";
  request.deviceId = "device-order";
  const auto code = store.items().front().machineCode;
  request.events = {{"ev-9", "inventory.adjust", code, 5, ""},
                    {"ev-10", "inventory.adjust", code, -8, ""},
                    {"ev-1", "inventory.adjust", code, 1, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  const auto pending = loadPendingDeviceSyncEvents(path, 10);
  assert(pending.size() == 3);
  assert(pending[0].eventId == "ev-9");
  assert(pending[1].eventId == "ev-10");
  assert(pending[2].eventId == "ev-1");
  filesystem::remove(path, cleanupError);
}

// The R1 shows the looked-up name, the user confirms it, and the change follows by the same code.
// Both must land on one part, whatever other parts carry that code as a vendor number.
void testScannerPreviewNamesTheAdjustedPart() {
  const auto path = testTempRoot() / "inventatory-preview-identity.db";
  for (const bool vendorPartFirst : {true, false}) {
    error_code cleanupError;
    filesystem::remove(path, cleanupError);
    auto diode = mergeTestItem("diode", "Diode", 5);
    diode.machineCode = "0001";
    diode.sku = "1234";
    auto capacitor = mergeTestItem("capacitor", "Capacitor", 5);
    capacitor.machineCode = "1234";
    InventoryStore store;
    store.items() = vendorPartFirst ? vector<InventoryItem>{diode, capacitor} : vector<InventoryItem>{capacitor, diode};
    assert(store.save(path));

    const auto preview = lookupDeviceItem(path, {"lookup", "1234"});
    const auto adjusted = applyDeviceQuantity(store, {"r1-a", "event", "1234", 1});
    assert(preview.status == "found");
    assert(preview.itemName == "Capacitor");
    assert(adjusted.ok);
    assert(adjusted.item == preview.itemName);
    assert(store.findById("diode")->quantity == 5);
    assert(store.findById("capacitor")->quantity == 6);
  }

  // A number only a vendor uses cannot be adjusted, so it is not previewed either.
  InventoryStore store;
  auto terminal = mergeTestItem("terminal", "Terminal", 5);
  terminal.machineCode = "0001";
  terminal.sku = "5015";
  auto left = mergeTestItem("left", "Left connector", 5);
  left.machineCode = "0002";
  left.digikeyPartNumber = "WM-1-ND";
  auto right = mergeTestItem("right", "Right connector", 5);
  right.machineCode = "0003";
  right.sku = "wm-1-nd";
  auto single = mergeTestItem("single", "Single connector", 5);
  single.machineCode = "0004";
  single.digikeyPartNumber = "WM-2-ND";
  single.sku = "WM-2-ND";
  store.items() = {terminal, left, right, single};
  assert(store.save(path));
  assert(lookupDeviceItem(path, {"lookup", "5015"}).status == "not_found");
  assert(applyDeviceQuantity(store, {"r1-a", "event", "5015", 1}).httpStatus == 404);
  // Two parts answer to this number, so neither name is offered.
  assert(lookupDeviceItem(path, {"lookup", "WM-1-ND"}).status == "not_found");
  assert(lookupDeviceItem(path, {"lookup", "wm-2-nd"}).itemName == "Single connector");
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
}

// The name of a long-named part comes from its own row. Reading the whole workspace took longer
// than the R1 waits, so this one must answer even where the workspace itself does not load.
void testScannerLongNameLookupReadsOneRow() {
  const auto path = testTempRoot() / "inventatory-long-name-lookup.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  auto item = mergeTestItem("long", "CAP CER 100NF 50V X7R 0603 AUTOMOTIVE GRADE SOFT TERMINATION", 5);
  item.machineCode = "0001";
  item.category = "Ceramic Capacitors";
  InventoryStore store;
  store.items() = {item};
  assert(store.save(path));
  assert(ensureInventoryCommitHistory(path, store));
  const auto expected = deviceItemName(store.items().front());
  assert(!expected.empty());
  assert(expected.size() <= kDeviceItemNameLimit);
  {
    SqliteConnection connection;
    assert(openDatabase(path, connection));
    assert(execSql(connection, "UPDATE inventatory_inventory_commits SET committed_at=-1"));
  }
  InventoryStore unreadable;
  assert(!unreadable.load(path));
  const auto lookup = lookupDeviceItem(path, {"lookup", "0001"});
  assert(lookup.status == "found");
  assert(lookup.itemName == expected);
  filesystem::remove(path, cleanupError);
}

// A workspace with one part (code 0001, stock 5) that takes scans from one device.
struct ScanInboxFixture {
  filesystem::path path;
  InventoryStore store;
  ScannerRetryState retry;
  DeviceSyncRequest request;

  explicit ScanInboxFixture(const string& name) : path(testTempRoot() / (name + ".db")) {
    error_code cleanupError;
    filesystem::remove(path, cleanupError);
    auto item = mergeTestItem("part", "Part", 5);
    item.machineCode = "0001";
    store.items() = {item};
    assert(store.save(path));
    assert(ensureInventoryCommitHistory(path, store));
    request.protocolVersion = 1;
    request.requestId = name;
    request.deviceId = "device-a";
  }

  DeviceSyncResponse sync(const vector<DeviceSyncEvent>& events, const vector<string>& acks = {}) {
    request.events = events;
    request.resultAcks = acks;
    DeviceSyncResponse response;
    string error;
    assert(acceptDeviceSyncEvents(path, request, response, error));
    assert(response.acceptedEventIds.size() == events.size());
    return response;
  }

  void applyNext() {
    auto step = runScannerEventStep(path, store, &store, retry, chrono::steady_clock::now(), 1);
    assert(step.outcome == ScannerEventOutcome::Committed);
    store = move(step.committed);
  }
};

// The R1 can acknowledge a failure after the user has already retried it on the desktop. That
// acknowledgment must not hide the new outcome.
void testScannerRetriedResultSurvivesOldAcknowledgment() {
  ScanInboxFixture fixture("inventatory-retried-result");
  const DeviceSyncEvent scan{"scan-1", "inventory.adjust", "0002", 1, ""};
  fixture.sync({scan});
  fixture.applyNext();
  const auto failure = fixture.sync({}).results;
  assert(failure.size() == 1);
  assert(failure.front().status == "failed");
  const auto listed = loadDeviceSyncEventRecords(fixture.path);
  assert(listed.size() == 1);
  assert(deviceSyncEventFailed(listed.front()));

  // The user gives the part that code and retries. The scan now applies.
  fixture.store.items().front().machineCode = "0002";
  assert(fixture.store.save(fixture.path));
  size_t retried = 0;
  assert(retryFailedDeviceSyncEvents(fixture.path, retried));
  assert(retried == 1);
  assert(!deviceSyncEventFailed(loadDeviceSyncEventRecords(fixture.path).front()));
  fixture.applyNext();

  const auto success = fixture.sync({}, {failure.front().resultId}).results;
  assert(success.size() == 1);
  assert(success.front().status == "completed");
  assert(success.front().quantity == 6);
  assert(success.front().eventId == "scan-1");
  assert(success.front().resultId != failure.front().resultId);
  assert(fixture.sync({}, {success.front().resultId}).results.empty());
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);

  // The longest event id a device may send still leaves an id the desktop accepts back.
  const auto plan = planScannerEvent({string(96, 'e'), "inventory.adjust", "0001", 1, "device-a"}, fixture.store);
  assert(plan.result.resultId.size() <= 96);
}

// An R1 that never heard the answer sends its scan again, however much later that is.
void testScannerRepeatedScanAppliesOnce() {
  ScanInboxFixture fixture("inventatory-repeated-scan");
  const DeviceSyncEvent first{"scan-0", "inventory.adjust", "0001", 1, ""};
  fixture.sync({first});
  fixture.applyNext();
  const auto acknowledged = fixture.sync({}).results.front().resultId;
  fixture.sync({}, {acknowledged});
  {
    // 300 later scans, all answered: more than the desktop used to remember.
    SqliteConnection connection;
    assert(openDatabase(fixture.path, connection));
    assert(execSql(connection, R"SQL(
        WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<300)
        INSERT INTO inventatory_device_events (event_id, device_id, event_type, event_code, event_value,
          state, result_id, result_status, result_acknowledged, received_at, completed_at)
        SELECT 'later-'||i, 'device-a', 'inventory.adjust', '0001', 1, 'completed', 'later-result-'||i,
          'completed', 1, unixepoch()+i, unixepoch()+i FROM n)SQL"));
  }
  fixture.sync({});
  fixture.sync({first});
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  assert(loadInventoryMovements(fixture.path).size() == 1);
  assert(diskQuantity(fixture.path, "part") == 6);

  // A discarded scan stays discarded too, and is no longer listed.
  const DeviceSyncEvent unknown{"scan-unknown", "inventory.adjust", "0002", 1, ""};
  fixture.sync({unknown});
  fixture.applyNext();
  size_t discarded = 0;
  assert(discardFailedDeviceSyncEvents(fixture.path, discarded));
  assert(discarded == 1);
  assert(findEventRecord(loadDeviceSyncEventRecords(fixture.path, 1000), "scan-unknown") == nullptr);
  const auto repeated = fixture.sync({unknown});
  assert(repeated.results.empty());
  assert(repeated.pendingCount == 0);
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  size_t retried = 0;
  assert(retryFailedDeviceSyncEvents(fixture.path, retried));
  assert(retried == 0);
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
}

// One refused scan ends the batch, so nothing behind it is applied while it still sits in the R1's queue.
void testScannerBatchStopsAtRefusedScan() {
  ScanInboxFixture fixture("inventatory-refused-in-batch");
  fixture.sync({{"scan-2", "inventory.adjust", "0001", 1, ""}});
  fixture.applyNext();
  const DeviceSyncEvent before{"scan-1", "inventory.adjust", "0001", 1, ""};
  const DeviceSyncEvent clash{"scan-2", "inventory.adjust", "0001", 7, ""};
  const DeviceSyncEvent after{"scan-3", "inventory.adjust", "0001", 1, ""};
  fixture.request.events = {before, clash, after};
  fixture.request.resultAcks.clear();
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(fixture.path, fixture.request, response, error));
  assert(response.acceptedEventIds == vector<string>{"scan-1"});
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).size() == 1);

  // The clash is now the device's head and refuses the request, so the R1 can say it is blocked.
  fixture.request.events = {clash, after};
  assert(!acceptDeviceSyncEvents(fixture.path, fixture.request, response, error));
  assert(!error.empty());
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).size() == 1);

  // Once the user drops it on the R1, the scan behind it goes through.
  assert(fixture.sync({after}).acceptedEventIds.size() == 1);
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).size() == 2);
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
}

// The R1 warns about the desktop from this age, so only scans the desktop has not applied yet count.
void testScannerPendingAgeIgnoresUnseenResults() {
  ScanInboxFixture fixture("inventatory-pending-age");
  fixture.sync({{"scan-1", "inventory.adjust", "0001", 1, ""}});
  const auto age = [&](const char* sql) {
    sqlite3* db = nullptr;
    assert(sqlite3_open(fixture.path.u8string().c_str(), &db) == SQLITE_OK);
    assert(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
  };
  age("UPDATE inventatory_device_events SET received_at=unixepoch()-20");
  auto reply = fixture.sync({});
  assert(reply.pendingCount == 1);
  assert(reply.pendingSeconds >= 20);

  fixture.applyNext();
  reply = fixture.sync({});
  assert(reply.pendingCount == 1);
  assert(reply.pendingSeconds == 0);
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
}

// Scans left on an R1 when it is paired to another workspace, or to a restored copy, change no stock by
// themselves.
void testScannerLeftoverScansWaitForReview() {
  ScanInboxFixture fixture("inventatory-leftover-scans");
  const DeviceSyncEvent known{"scan-0", "inventory.adjust", "0001", 1, ""};
  fixture.sync({known});
  fixture.applyNext();
  assert(holdDeviceScansForReview(fixture.path));

  // Two batches from a queue of three, one of them already applied here.
  const DeviceSyncEvent kept{"scan-1", "inventory.adjust", "0001", 2, ""};
  const DeviceSyncEvent dropped{"scan-2", "inventory.adjust", "0001", 4, ""};
  fixture.request.queueDepth = 3;
  auto reply = fixture.sync({known, kept});
  fixture.request.queueDepth = 1;
  reply = fixture.sync({dropped});
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  assert(diskQuantity(fixture.path, "part") == 6);
  int review = 0;
  for (const auto& result : reply.results) {
    if (result.code != kDeviceScanNeedsReview) continue;
    assert(result.status == "failed");
    assert(!result.resultId.empty());
    ++review;
  }
  assert(review == 2);
  const auto record = [&](const string& id) { return *findEventRecord(loadDeviceSyncEventRecords(fixture.path), id); };
  assert(deviceSyncEventFailed(record("scan-1")));
  assert(!deviceSyncEventFailed(record("scan-0")));

  // An empty queue ends the hold: the next scan applies at once. The older ones still wait.
  fixture.request.queueDepth = 0;
  fixture.sync({});
  fixture.request.queueDepth = 1;
  fixture.sync({{"scan-3", "inventory.adjust", "0001", 1, ""}});
  fixture.applyNext();
  assert(diskQuantity(fixture.path, "part") == 7);

  // A scan that went wrong here is retried or dropped without touching the held ones.
  size_t count = 0;
  fixture.sync({{"scan-bad", "inventory.adjust", "0404", 1, ""}});
  fixture.applyNext();
  assert(deviceSyncEventFailed(record("scan-bad")));
  assert(!deviceSyncEventHeld(record("scan-bad")));
  assert(retryFailedDeviceSyncEvents(fixture.path, count));
  assert(count == 1);
  fixture.applyNext();
  assert(discardFailedDeviceSyncEvents(fixture.path, count));
  assert(count == 1);
  assert(deviceSyncEventHeld(record("scan-1")));
  assert(deviceSyncEventHeld(record("scan-2")));
  assert(diskQuantity(fixture.path, "part") == 7);

  // Each held scan is decided on its own, and applied once.
  assert(decideHeldDeviceScans(fixture.path, HeldScanDecision::Apply, "scan-1", count));
  assert(count == 1);
  fixture.applyNext();
  assert(diskQuantity(fixture.path, "part") == 9);
  assert(deviceSyncEventHeld(record("scan-2")));
  assert(decideHeldDeviceScans(fixture.path, HeldScanDecision::Apply, "scan-1", count));
  assert(count == 0);
  assert(decideHeldDeviceScans(fixture.path, HeldScanDecision::Apply, "", count));
  assert(count == 1);
  fixture.applyNext();
  fixture.sync({kept, dropped});
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  assert(diskQuantity(fixture.path, "part") == 13);

  // Discard drops them for good, and a file without the hold table takes one.
  {
    SqliteConnection connection;
    assert(openDatabase(fixture.path, connection));
    assert(execSql(connection, "DROP TABLE inventatory_scanner_hold"));
  }
  assert(holdDeviceScansForReview(fixture.path));
  const DeviceSyncEvent unwanted{"scan-4", "inventory.adjust", "0001", 9, ""};
  fixture.sync({unwanted});
  assert(decideHeldDeviceScans(fixture.path, HeldScanDecision::Drop, "scan-4", count));
  assert(count == 1);
  fixture.sync({unwanted});
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  assert(diskQuantity(fixture.path, "part") == 13);
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
}

// A restored copy may hold scans that waited when the backup was made and were applied after it.
void testRestoreHoldsScansAlreadyWaiting() {
  ScanInboxFixture fixture("inventatory-restored-waiting-scans");
  const auto before = diskQuantity(fixture.path, "part");
  const DeviceSyncEvent waiting{"scan-1", "inventory.adjust", "0001", 2, ""};
  fixture.sync({waiting});
  // Pairing keeps what this workspace already took in.
  assert(holdDeviceScansForReview(fixture.path));
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).size() == 1);
  assert(holdDeviceScansForReview(fixture.path, DeviceScanHold::NewAndWaitingScans));
  assert(loadPendingDeviceSyncEvents(fixture.path, 4).empty());
  const auto records = loadDeviceSyncEventRecords(fixture.path);
  assert(deviceSyncEventHeld(*findEventRecord(records, "scan-1")));
  assert(diskQuantity(fixture.path, "part") == before);
  size_t count = 0;
  assert(decideHeldDeviceScans(fixture.path, HeldScanDecision::Apply, "", count));
  assert(count == 1);
  fixture.applyNext();
  assert(diskQuantity(fixture.path, "part") == before + 2);
  error_code cleanupError;
  filesystem::remove(fixture.path, cleanupError);
}

// Different parts often carry the same vendor name. The detail is the first property that is this part's alone.
void testSameNamePartsGetADetail() {
  auto part = [](const string& id, const string& name, const string& maker, const string& number) {
    auto item = mergeTestItem(id, name, 5);
    item.manufacturer = maker;
    item.vendorMetadata.manufacturerPartNumber = number;
    return item;
  };
  auto drawer = part("drawer", "Knob", "", "");
  drawer.location = "Drawer 2";
  auto inbox = part("inbox", "Knob", "", "");
  inbox.location = "Scan Inbox";
  const vector<InventoryItem> items = {
      part("yageo", "CAP CER 0.1UF 16V X7R 0603", "YAGEO", "CC0603KRX7R7BB104"),
      part("kemet", "cap cer 0.1uf 16v x7r 0603 ", "KEMET", "C0603C104K4RACTU"),
      part("same-a", "Header", "Wurth", "61300211121"),
      part("same-b", "Header", "Harwin", "61300211121"),
      drawer,
      inbox,
      part("alone", "Crystal", "Abracon", "ABS07"),
  };
  const auto detail = [&](const string& id) {
    return sameNameDetail(*find_if(items.begin(), items.end(),
                                   [&](const InventoryItem& item) { return item.id == id; }),
                          items, {});
  };
  assert(detail("yageo") == "CC0603KRX7R7BB104");
  assert(detail("kemet") == "C0603C104K4RACTU");
  // One part number on both: the maker tells them apart.
  assert(detail("same-a") == "Wurth");
  assert(detail("same-b") == "Harwin");
  // Only the place is left, and an inbox is not a place.
  assert(detail("drawer") == "Drawer 2");
  assert(detail("inbox").empty());
  assert(detail("alone").empty());
}

// The R1 must name the part before and after the change in the same words, with the part number whole.
void testScannerNamesSameNamePartsApart() {
  const auto path = testTempRoot() / "inventatory-same-name-scan.db";
  error_code cleanupError;
  filesystem::remove(path, cleanupError);
  const vector<pair<string, string>> switches = {{"0001", "PTS645SK95-2 LFS"}, {"0002", "PTS645SM95-2 LFS"}};
  InventoryStore store;
  for (const auto& [code, number] : switches) {
    auto item = mergeTestItem("switch-" + code, "SWITCH TACTILE SPST-NO 0.05A 12V", 5);
    item.category = "Tactile Switches";
    item.machineCode = code;
    item.vendorMetadata.manufacturerPartNumber = number;
    store.items().push_back(item);
  }
  auto other = mergeTestItem("other", "10k resistor", 5);
  other.machineCode = "0003";
  store.items().push_back(other);
  assert(store.save(path));
  for (const auto& [code, number] : switches) {
    const auto preview = lookupDeviceItem(path, {"lookup", code});
    const auto adjusted = applyDeviceQuantity(store, {"r1-a", "event-" + code, code, 1});
    assert(preview.status == "found");
    assert(adjusted.ok);
    assert(adjusted.item == preview.itemName);
    assert(preview.itemName.size() <= kDeviceDetailedNameLimit);
    assert(preview.itemName.size() > number.size());
    assert(preview.itemName.compare(preview.itemName.size() - number.size(), number.size(), number) == 0);
  }
  assert(lookupDeviceItem(path, {"lookup", "0003"}).itemName == "10k resistor");
  filesystem::remove(path, cleanupError);
}

void testDeviceQuantityDeltaClamping() {
  DeviceQuantityRequest request;
  InventoryStore store;
  InventoryItem item;
  item.id = "scan-r1-item";
  item.inventatoryId = "Inventatory:R-00123";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.quantity = 5;
  store.items().push_back(item);
  request = {"r1-a", "req-3", "0002", -12};
  const auto clamped = applyDeviceQuantity(store, request);
  assert(clamped.ok);
  assert(clamped.requestedDelta == -12);
  assert(clamped.appliedDelta == -5);
  assert(clamped.quantity == 0);
  request = {"r1-a", "req-4", "Inventatory:R-0002", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
  request = {"r1-a", "req-5", "R123", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
  request = {"r1-a", "req-6", "308-1571-1-ND", 2};
  assert(applyDeviceQuantity(store, request).httpStatus == 400);
}

void testScanConfigSaveAndLoad() {
  const auto configPath = testTempRoot() / "inventatory-scanner-config-test.conf";
  const InventatoryScanConfig expected{"r1-test", string(64, 'a'), "192.168.1.2", 8080, true};
  assert(saveInventatoryScanConfig(configPath, expected));
  InventatoryScanConfig loaded;
  assert(loadInventatoryScanConfig(configPath, loaded));
  assert(loaded.deviceId == expected.deviceId);
  assert(loaded.token.empty());
  assert(loaded.fallbackHost == expected.fallbackHost);
  assert(loaded.fallbackPort == expected.fallbackPort);
  assert(loaded.setupComplete);
  assert(loaded.paired());

  const auto pendingPath = testTempRoot() / "inventatory-scanner-config-pending-test.conf";
  const InventatoryScanConfig pending{"", string(64, 'b'), "", 0, true};
  assert(saveInventatoryScanConfig(pendingPath, pending));
  InventatoryScanConfig pendingLoaded;
  assert(loadInventatoryScanConfig(pendingPath, pendingLoaded));
  assert(pendingLoaded.setupComplete);
  assert(pendingLoaded.paired());
  filesystem::remove(pendingPath);

  const auto legacyPath = testTempRoot() / "inventatory-scanner-config-legacy-test.conf";
  {
    ofstream legacy(legacyPath, ios::trunc);
    legacy << "device_id=r1-legacy\n"
           << "fallback_host=192.168.1.3\n"
           << "fallback_port=8081\n";
  }
  InventatoryScanConfig legacyLoaded;
  assert(loadInventatoryScanConfig(legacyPath, legacyLoaded));
  assert(legacyLoaded.setupComplete);
  filesystem::remove(legacyPath);

  {
    ofstream truncated(configPath, ios::trunc);
    truncated << "device_id=r1-test\n";
  }
  assert(!loadInventatoryScanConfig(configPath, loaded));
  filesystem::remove(configPath);
  assert(generateInventatoryScanToken().size() == 64);
  assert(deviceRequestMac("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", "POST",
                          "/api/v1/device/sync", "r1-test", 42, R"({"protocolVersion":1})") ==
         "ae44ba492ad3904c9cc811175493d3be47f86b46c8f91389471716142986a018");
  assert(deviceResponseMac("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", 42, 200,
                           R"({"ok":true})") == "8ecd193c2722b403a2424662a00f80010bbeef54076bbefb9c9f68c95976113f");
}

void testHttpWorkspaceIsolationAndPortSelection() {
  const auto stateDirectory = testTempRoot() / "inventatory-http-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const auto replayState = stateDirectory / "replay.state";
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-secure";
  const string body =
      R"({"protocolVersion":1,"requestId":"secure-sync","deviceId":"r1-secure","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  atomic<int> syncCalls{0};
  auto onSync = [&syncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++syncCalls;
    response.requestId = request.requestId;
    return true;
  };

  // Replay files are per workspace: a new token rejects the old one and restarts counters at one.
  const auto workspaceA = stateDirectory / "workspace-a";
  const auto workspaceB = stateDirectory / "workspace-b";
  const auto replayA = inventatoryScanReplayStatePath(workspaceA);
  const auto replayB = inventatoryScanReplayStatePath(workspaceB);
  const string workspaceBToken = "222202030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  atomic<int> isolatedSyncCalls{0};
  auto isolatedOnSync = [&isolatedSyncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++isolatedSyncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer workspaceServerA;
  workspaceServerA.setDeviceCredentials(deviceId, token, replayA);
  assert(workspaceServerA.start(freeScannerTestPort(), isolatedOnSync));
  const auto workspaceAResponse = sendLocalHttpRequest(workspaceServerA.port(),
                                                       signedSyncRequest(token, deviceId, 7, body));
  assert(workspaceAResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  workspaceServerA.stop();
  assert(filesystem::exists(replayA));

  LocalHttpServer workspaceServerB;
  workspaceServerB.setDeviceCredentials(deviceId, workspaceBToken, replayB);
  assert(workspaceServerB.start(freeScannerTestPort(), isolatedOnSync));
  const auto oldWorkspaceRequest = sendLocalHttpRequest(workspaceServerB.port(),
                                                        signedSyncRequest(token, deviceId, 8, body));
  assert(oldWorkspaceRequest.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  const auto workspaceBResponse = sendLocalHttpRequest(workspaceServerB.port(),
                                                       signedSyncRequest(workspaceBToken, deviceId, 1, body));
  assert(workspaceBResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  workspaceServerB.stop();
  assert(filesystem::exists(replayB));
  assert(isolatedSyncCalls == 2);

  {
    // A port that already has a listener is never shared: the second server moves to the next one.
    LocalHttpServer firstListener;
    firstListener.setDeviceCredentials(deviceId, token, stateDirectory / "listener-first.state");
    LocalHttpServer secondListener;
    secondListener.setDeviceCredentials(deviceId, token, stateDirectory / "listener-second.state");
    assert(firstListener.start(freeScannerTestPort(), isolatedOnSync));
    assert(secondListener.start(freeScannerTestPort(), isolatedOnSync));
    assert(secondListener.port() != firstListener.port());
    secondListener.stop();
    firstListener.stop();
  }

  LocalHttpServer server;
  server.setDeviceCredentials(deviceId, token, replayState);
  assert(server.start(freeScannerTestPort(), onSync));
  const auto boundAddresses = server.addresses();
  const auto privateAddresses = privateLocalAddresses();
  assert(boundAddresses.size() == 1);
  assert(boundAddresses.front() == (privateAddresses.empty() ? "127.0.0.1" : privateAddresses.front()));
  assert(boundAddresses.front() != "0.0.0.0");
  const auto firstRequest = signedSyncRequest(token, deviceId, 42, body);
  const auto accepted = sendLocalHttpRequest(server.port(), firstRequest);
  assert(accepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(accepted.find("X-Inventatory-Mac:") != string::npos);
  assert(accepted.find(token) == string::npos);
  assert(syncCalls == 1);

  auto modifiedRequest = firstRequest;
  const auto firmwareVersion = modifiedRequest.find("0.1.0");
  assert(firmwareVersion != string::npos);
  modifiedRequest.replace(firmwareVersion, 5, "9.9.9");
  const auto modified = sendLocalHttpRequest(server.port(), modifiedRequest);
  assert(modified.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  assert(syncCalls == 1);

  auto duplicateLength = firstRequest;
  const auto lengthEnd = duplicateLength.find("\r\n", duplicateLength.find("Content-Length:"));
  assert(lengthEnd != string::npos);
  duplicateLength.insert(lengthEnd + 2, "Content-Length: " + to_string(body.size()) + "\r\n");
  const auto duplicateLengthResponse = sendLocalHttpRequest(server.port(), duplicateLength);
  assert(duplicateLengthResponse.rfind("HTTP/1.1 400 Bad Request", 0) == 0);
  assert(syncCalls == 1);

  const auto replayed = sendLocalHttpRequest(server.port(), firstRequest);
  assert(replayed.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 1);

  vector<NativeSocket> slowClients;
  // The server takes connections in order, so these four are there before the next request.
  for (int index = 0; index < 4; ++index) slowClients.push_back(connectSlowLocalClient(server.port()));
  const auto before = chrono::steady_clock::now();
  const auto nextResponse = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 43, body));
  const auto elapsed = chrono::steady_clock::now() - before;
  for (const auto client : slowClients) closeSocket(client);
  assert(nextResponse.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(elapsed < chrono::seconds(1));
  assert(syncCalls == 2);

  // Eight waiting connections are the limit for one address, and 16 for all. The four from above may still
  // count for a moment, so it can take a few more than eight until the server refuses one.
  vector<NativeSocket> floodClients;
  for (int index = 0; index < 8; ++index) floodClients.push_back(connectSlowLocalClient(server.port()));
  assert(waitFor([&] {
    if (sendLocalHttpRequest(server.port(), "GET / HTTP/1.1\r\n\r\n").empty()) return true;
    floodClients.push_back(connectSlowLocalClient(server.port()));
    return false;
  }));
  assert(floodClients.size() < 16);
  assert(syncCalls == 2);
  for (const auto client : floodClients) closeSocket(client);
  assert(waitFor([&] {
    const auto response = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 44, body));
    return response.rfind("HTTP/1.1 200 OK", 0) == 0;
  }));
  assert(syncCalls == 3);

  const string rotatedToken = "111102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  server.setDeviceCredentials(deviceId, rotatedToken, replayState);
  const auto oldTokenAfterRotation = sendLocalHttpRequest(server.port(), signedSyncRequest(token, deviceId, 44, body));
  assert(oldTokenAfterRotation.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);
  const auto newTokenAfterRotation = sendLocalHttpRequest(server.port(),
                                                          signedSyncRequest(rotatedToken, deviceId, 44, body));
  assert(newTokenAfterRotation.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 4);
  server.stop();

  LocalHttpServer restarted;
  restarted.setDeviceCredentials(deviceId, rotatedToken, replayState);
  assert(restarted.start(freeScannerTestPort(), onSync));
  const auto persistedReplay = sendLocalHttpRequest(restarted.port(),
                                                    signedSyncRequest(rotatedToken, deviceId, 44, body));
  assert(persistedReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  restarted.stop();

#ifndef _WIN32
  {
    // Sockets must be close-on-exec, so a helper spawned while the service runs (xdg-open, a
    // browser) cannot keep the scanner port bound.
    const auto cloexecSocketsOnPort = [](uint16_t port, size_t& found) {
      bool allCloexec = true;
      found = 0;
      for (const auto& entry : filesystem::directory_iterator("/proc/self/fd")) {
        const int descriptor = atoi(entry.path().filename().string().c_str());
        sockaddr_in local{};
        socklen_t localSize = sizeof(local);
        if (getsockname(descriptor, reinterpret_cast<sockaddr*>(&local), &localSize) != 0 ||
            local.sin_family != AF_INET || ntohs(local.sin_port) != port)
          continue;
        ++found;
        const int flags = fcntl(descriptor, F_GETFD);
        if (flags < 0 || (flags & FD_CLOEXEC) == 0) allCloexec = false;
      }
      return allCloexec;
    };

    // The child and the rebinding server must reuse this port.
    const uint16_t reusedPort = freeScannerTestPort();
    LocalHttpServer inheritServer;
    inheritServer.setDeviceCredentials(deviceId, rotatedToken, replayState);
    assert(inheritServer.start(reusedPort, onSync));
    const uint16_t inheritPort = inheritServer.port();
    assert(inheritPort == reusedPort);
    const NativeSocket inheritClient = connectSlowLocalClient(inheritPort);
    // Wait for the accepted connection; the listener and that socket must both be close-on-exec.
    size_t socketsOnPort = 0;
    bool allCloexec = false;
    assert(waitFor([&] {
      allCloexec = cloexecSocketsOnPort(inheritPort, socketsOnPort);
      return socketsOnPort >= 2;
    }));
    assert(socketsOnPort == 2);
    assert(allCloexec);

    inheritServer.stop();
    closeSocket(inheritClient);

    // A previous instance spawns a helper, as opening a link does, then exits without stop().
    // The helper must not keep the port in LISTEN.
    int execReady[2]{-1, -1};
    int helperReport[2]{-1, -1};
    assert(pipe2(execReady, O_CLOEXEC) == 0);
    assert(pipe2(helperReport, O_CLOEXEC) == 0);
    const pid_t previousInstance = fork();
    assert(previousInstance >= 0);
    if (previousInstance == 0) {
      LocalHttpServer previous;
      previous.setDeviceCredentials(deviceId, rotatedToken, replayState);
      if (!previous.start(reusedPort, onSync)) _exit(2);
      const pid_t helper = fork();
      if (helper < 0) _exit(3);
      if (helper == 0) {
        execl("/bin/sleep", "sleep", "30", static_cast<char*>(nullptr));
        _exit(127);
      }
      close(execReady[1]);
      char readyByte = 0;
      // EOF arrives only once the helper has exec'd (or died): its inherited copies are final.
      while (read(execReady[0], &readyByte, 1) < 0 && errno == EINTR) {}
      if (write(helperReport[1], &helper, sizeof(helper)) != static_cast<ssize_t>(sizeof(helper))) _exit(4);
      _exit(0);
    }
    close(execReady[0]);
    close(execReady[1]);
    close(helperReport[1]);
    pid_t helperPid = -1;
    const ssize_t reported = read(helperReport[0], &helperPid, sizeof(helperPid));
    close(helperReport[0]);
    int previousStatus = 0;
    assert(waitpid(previousInstance, &previousStatus, 0) == previousInstance);
    assert(reported == static_cast<ssize_t>(sizeof(helperPid)));
    assert(WIFEXITED(previousStatus));
    assert(WEXITSTATUS(previousStatus) == 0);

    LocalHttpServer rebound;
    rebound.setDeviceCredentials(deviceId, rotatedToken, replayState);
    const bool reboundStarted = rebound.start(reusedPort, onSync);
    const uint16_t reboundPort = reboundStarted ? rebound.port() : 0;
    rebound.stop();
    kill(helperPid, SIGKILL);
    waitpid(helperPid, nullptr, 0);
    assert(reboundStarted);
    assert(reboundPort == reusedPort);
  }
#endif

  const auto concurrentReplayState = stateDirectory / "concurrent-replay.state";
  atomic<int> concurrentSyncCalls{0};
  atomic<bool> duplicateRequestStarted{false};
  string duplicateResponse;
  uint16_t concurrentPort = 0;
  auto concurrentOnSync = [&](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    ++concurrentSyncCalls;
    if (!duplicateRequestStarted.exchange(true)) {
      duplicateResponse = sendLocalHttpRequest(concurrentPort, signedSyncRequest(token, deviceId, 100, body), 1000);
    }
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer concurrentServer;
  concurrentServer.setDeviceCredentials(deviceId, token, concurrentReplayState);
  assert(concurrentServer.start(freeScannerTestPort(), concurrentOnSync));
  concurrentPort = concurrentServer.port();
  const auto concurrentAccepted = sendLocalHttpRequest(concurrentServer.port(),
                                                       signedSyncRequest(token, deviceId, 100, body));
  assert(concurrentAccepted.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(duplicateResponse.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(concurrentSyncCalls == 1);
  concurrentServer.stop();

  const auto rotationReplayState = stateDirectory / "rotation-replay.state";
  atomic<bool> rotationCallbackEntered{false};
  atomic<bool> releaseRotationCallback{false};
  atomic<bool> rotationFinished{false};
  string rotationResponse;
  auto rotationOnSync = [&](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
    rotationCallbackEntered.store(true);
    while (!releaseRotationCallback.load()) this_thread::sleep_for(chrono::milliseconds(1));
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer rotationServer;
  rotationServer.setDeviceCredentials(deviceId, token, rotationReplayState);
  assert(rotationServer.start(freeScannerTestPort(), rotationOnSync));
  const auto rotationRequest = signedSyncRequest(token, deviceId, 200, body);
  thread rotationRequestThread(
      [&] { rotationResponse = sendLocalHttpRequest(rotationServer.port(), rotationRequest); });
  assert(waitFor([&] { return rotationCallbackEntered.load(); }));
  thread credentialRotationThread([&] {
    rotationServer.setDeviceCredentials(deviceId, rotatedToken, rotationReplayState);
    rotationFinished.store(true);
  });
  // Rotation must not wait for a callback; the epoch invalidates the in-flight request.
  assert(waitFor([&] { return rotationFinished.load(); }));
  releaseRotationCallback.store(true);
  rotationRequestThread.join();
  credentialRotationThread.join();
  assert(rotationResponse.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  rotationServer.stop();

  const auto retryReplayState = stateDirectory / "retry-replay.state";
  atomic<int> retrySyncCalls{0};
  auto retryOnSync = [&retrySyncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response, string& error) {
    if (++retrySyncCalls == 1) {
      error.assign(9000, 'E');
      return false;
    }
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer retryServer;
  retryServer.setDeviceCredentials(deviceId, token, retryReplayState);
  assert(retryServer.start(freeScannerTestPort(), retryOnSync));
  const auto failedSync = sendLocalHttpRequest(retryServer.port(), signedSyncRequest(token, deviceId, 101, body));
  assert(failedSync.rfind("HTTP/1.1 503 Service Unavailable", 0) == 0);
  assert(failedSync.size() < 5000);
  assert(failedSync.find(string(257, 'E')) == string::npos);
  const auto retriedSync = sendLocalHttpRequest(retryServer.port(), signedSyncRequest(token, deviceId, 101, body));
  assert(retriedSync.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(retrySyncCalls == 2);
  retryServer.stop();

  const auto overflowReplayState = stateDirectory / "overflow-replay.state";
  atomic<int> overflowSyncCalls{0};
  auto overflowOnSync = [&overflowSyncCalls](const DeviceSyncRequest&, DeviceSyncResponse& response, string&) {
    ++overflowSyncCalls;
    response.requestId = string(kInventatoryScanResponseBodyLimit + 1U, 'X');
    return true;
  };
  LocalHttpServer overflowServer;
  overflowServer.setDeviceCredentials(deviceId, token, overflowReplayState);
  assert(overflowServer.start(freeScannerTestPort(), overflowOnSync));
  const auto oversizedResponse = sendLocalHttpRequest(overflowServer.port(),
                                                      signedSyncRequest(token, deviceId, 300, body));
  assert(oversizedResponse.rfind("HTTP/1.1 500 Internal Server Error", 0) == 0);
  assert(oversizedResponse.find("Device sync response exceeds the scanner limit") != string::npos);
  const auto oversizedResponseReplay = sendLocalHttpRequest(overflowServer.port(),
                                                            signedSyncRequest(token, deviceId, 300, body));
  assert(oversizedResponseReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(overflowSyncCalls == 1);
  overflowServer.stop();

  // A failed replay-marker write fails closed after the callback; the counter must not run again.
  const auto replayFailureParent = stateDirectory / "replay-failure-parent";
  {
    ofstream parentFile(replayFailureParent, ios::binary | ios::trunc);
    parentFile << "not a directory";
  }
  atomic<int> replayFailureSyncCalls{0};
  auto replayFailureOnSync = [&replayFailureSyncCalls](const DeviceSyncRequest& request, DeviceSyncResponse& response,
                                                       string&) {
    ++replayFailureSyncCalls;
    response.requestId = request.requestId;
    return true;
  };
  LocalHttpServer replayFailureServer;
  replayFailureServer.setDeviceCredentials(deviceId, token, replayFailureParent / "replay.state");
  assert(replayFailureServer.start(freeScannerTestPort(), replayFailureOnSync));
  const auto markerFailure = sendLocalHttpRequest(replayFailureServer.port(),
                                                  signedSyncRequest(token, deviceId, 201, body));
  assert(markerFailure.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(replayFailureSyncCalls == 1);
  const auto markerFailureReplay = sendLocalHttpRequest(replayFailureServer.port(),
                                                        signedSyncRequest(token, deviceId, 201, body));
  assert(markerFailureReplay.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(replayFailureSyncCalls == 1);
  replayFailureServer.stop();

  const auto corruptReplayState = stateDirectory / "corrupt-replay.state";
  {
    ofstream corrupt(corruptReplayState, ios::trunc);
    corrupt << "fingerprint=" << deviceTransportStateFingerprint(rotatedToken) << '\n' << "counter=not-a-counter\n";
  }
  LocalHttpServer corruptStateServer;
  corruptStateServer.setDeviceCredentials(deviceId, rotatedToken, corruptReplayState);
  assert(corruptStateServer.start(freeScannerTestPort(), onSync));
  const auto rejectedWithCorruptState = sendLocalHttpRequest(corruptStateServer.port(),
                                                             signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(rejectedWithCorruptState.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  corruptStateServer.stop();

  const auto malformedFingerprintState = stateDirectory / "malformed-fingerprint.state";
  {
    ofstream malformed(malformedFingerprintState, ios::trunc);
    malformed << "fingerprint=short\n"
              << "counter=1\n";
  }
  LocalHttpServer malformedFingerprintServer;
  malformedFingerprintServer.setDeviceCredentials(deviceId, rotatedToken, malformedFingerprintState);
  assert(malformedFingerprintServer.start(freeScannerTestPort(), onSync));
  const auto rejectedWithMalformedFingerprint = sendLocalHttpRequest(malformedFingerprintServer.port(),
                                                                     signedSyncRequest(rotatedToken, deviceId, 1,
                                                                                       body));
  assert(rejectedWithMalformedFingerprint.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 4);
  malformedFingerprintServer.stop();

  // State from an older pairing secret (a rotation that crashed before cleanup) is for another key.
  // The new key starts a fresh sequence, and the first accepted request rewrites the file.
  const auto foreignReplayState = stateDirectory / "foreign-replay.state";
  {
    ofstream foreign(foreignReplayState, ios::trunc);
    foreign << "fingerprint=" << deviceTransportStateFingerprint(token) << '\n' << "counter=50\n";
  }
  LocalHttpServer foreignStateServer;
  foreignStateServer.setDeviceCredentials(deviceId, rotatedToken, foreignReplayState);
  assert(foreignStateServer.start(freeScannerTestPort(), onSync));
  const auto acceptedWithForeignState = sendLocalHttpRequest(foreignStateServer.port(),
                                                             signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(acceptedWithForeignState.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(syncCalls == 5);
  {
    ifstream rewritten(foreignReplayState);
    stringstream rewrittenText;
    rewrittenText << rewritten.rdbuf();
    assert(rewrittenText.str() == "fingerprint=" + deviceTransportStateFingerprint(rotatedToken) + "\ncounter=1\n");
  }
  const auto replayedAfterForeignState = sendLocalHttpRequest(foreignStateServer.port(),
                                                              signedSyncRequest(rotatedToken, deviceId, 1, body));
  assert(replayedAfterForeignState.rfind("HTTP/1.1 409 Conflict", 0) == 0);
  assert(syncCalls == 5);
  foreignStateServer.stop();

  LocalHttpServer queuedStopServer;
  queuedStopServer.setDeviceCredentials(deviceId, rotatedToken, stateDirectory / "queued-stop.state");
  assert(queuedStopServer.start(freeScannerTestPort(), onSync));
  vector<NativeSocket> queuedSlowClients;
  for (int index = 0; index < 20; ++index) queuedSlowClients.push_back(connectSlowLocalClient(queuedStopServer.port()));
  sendLocalHttpRequest(queuedStopServer.port(), "GET / HTTP/1.1\r\n\r\n");  // Answered after the twenty are taken.
  const auto stopStarted = chrono::steady_clock::now();
  queuedStopServer.stop();
  const auto stopElapsed = chrono::steady_clock::now() - stopStarted;
  for (const auto client : queuedSlowClients) closeSocket(client);
  assert(stopElapsed < chrono::seconds(4));

  filesystem::remove_all(stateDirectory, cleanupError);
}

void testDeviceQuantityAdjustments() {
  InventoryStore store;
  InventoryItem item;
  item.id = "scan-r1-item";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.quantity = 5;
  InventoryItem secondItem = item;
  secondItem.id = "scan-r1-second-item";
  secondItem.machineCode = "0003";
  secondItem.partName = "1k resistor";
  secondItem.quantity = 7;
  store.items() = {item, secondItem};

  // Only the part with the scanned code changes.
  const auto taken = applyDeviceQuantity(store, {"r1-a", "req-9", "0002", -2});
  assert(taken.ok);
  assert(taken.appliedDelta == -2);
  assert(taken.quantity == 3);
  assert(taken.item == "10k resistor");
  const auto other = applyDeviceQuantity(store, {"r1-a", "req-10", "0003", 1});
  assert(other.ok);
  assert(other.item == "1k resistor");
  assert(other.appliedDelta == 1);
  assert(store.items().front().quantity == 3);
  assert(store.items().back().quantity == 8);

  // Taking more than there is stops at zero and says how many pieces were really taken.
  const auto rest = applyDeviceQuantity(store, {"r1-a", "req-11", "0002", -5});
  assert(rest.ok);
  assert(rest.appliedDelta == -3);
  assert(rest.quantity == 0);
  assert(store.items().front().quantity == 0);
  assert(statusResultJson(false, "Unauthorized device").find("Unauthorized device") != string::npos);
}

void testDeviceSyncRequestParsing() {
  DeviceSyncRequest request;
  string error;
  // An R1 that was offline reports its whole queue. Refusing the number would refuse every scan in it.
  const auto withQueue = [](int scans) {
    return R"({"protocolVersion":1,"requestId":"sync-q","deviceId":"r1-a","firmwareVersion":"0.2.5","mode":"ready","rssi":-48,"queueDepth":)" +
           to_string(scans) + R"(,"events":[],"resultAcks":[]})";
  };
  assert(parseDeviceSyncRequestJson(withQueue(128), request, error));
  assert(request.queueDepth == 128);
  assert(!parseDeviceSyncRequestJson(withQueue(129), request, error));
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-1","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"capabilities":["lcd.128x64"],"events":[{"eventId":"r1-a-77","type":"inventory.adjust","code":"0002","value":2}],"resultAcks":["r1-a-76-result"]})",
      request, error));
  assert(request.protocolVersion == kInventatoryScanTransportProtocolVersion);
  assert(request.events.size() == 1);
  assert(request.events.front().value == 2);
  assert(request.resultAcks.size() == 1);
  assert(!request.hasLookup);
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-9","code":"0002"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.lookupId == "lookup-9");
  assert(request.lookup.code == "0002");
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-digikey-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-dk-1","code":"718-2362-1-ND"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "718-2362-1-ND");
  // A component Data Matrix carries the manufacturer part number, spaces and all.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-mpn-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-mpn-1","code":"C1F 500"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "C1F 500");
  // A TME manufacturer part number with a '*' is a lookup code too.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-star-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"lookup-star-1","code":"DS1023-1*40S21"}})",
      request, error));
  assert(request.hasLookup);
  assert(request.lookup.code == "DS1023-1*40S21");
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-label","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"label_print","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"quickLabelPrint":{"requestId":"r1-a-label-1","presetIndex":2,"revision":3}})",
      request, error));
  assert(request.hasQuickLabelPrint);
  assert(request.quickLabelPrint.presetIndex == 2);
  assert(request.quickLabelPrint.revision == 3);

  // One decoder serves event fields and acks, so an identifier decodes the same in both places.
  const auto syncWith = [](const string& eventId, const string& code, const string& ack) {
    return R"({"protocolVersion":1,"requestId":"sync-json","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"events":[{"eventId":")" +
           eventId + R"(","type":"inventory.adjust","code":")" + code + R"(","value":1}],"resultAcks":[")" + ack +
           R"("]})";
  };
  assert(parseDeviceSyncRequestJson(syncWith(R"(a\nb\tc\b\f\"\\\/)", R"(µF)", R"(a\nb\tc\b\f\"\\\/)"), request, error));
  assert(request.events.front().eventId == "a\nb\tc\b\f\"\\/");
  assert(request.resultAcks.front() == request.events.front().eventId);
  assert(request.events.front().code ==
         "\xC2\xB5"
         "F");
  assert(parseDeviceSyncRequestJson(syncWith("e1", R"(€😀)", "e1-result"), request, error));
  assert(request.events.front().code == "\xE2\x82\xAC\xF0\x9F\x98\x80");
  assert(parseDeviceSyncRequestJson(syncWith("e1",
                                             "\xC2\xB5"
                                             "F",
                                             "e1-result"),
                                    request, error));
  assert(request.events.front().code ==
         "\xC2\xB5"
         "F");
  assert(parseDeviceSyncRequestJson(syncWith(R"(idé)", "0002", R"(idé)"), request, error));
  assert(request.events.front().eventId == "id\xC3\xA9");
  assert(request.resultAcks.front() == "id\xC3\xA9");
  // A NUL escape, unpaired surrogates and raw control characters are refused, not altered.
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(ab\u0000c)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", "0002", R"(ack\u0000)"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ud83d)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ud83dx)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", R"(\ude00)", "e1-result"), request, error));
  assert(!parseDeviceSyncRequestJson(syncWith("e1", "0002", string("a") + '\x01' + "b"), request, error));
  // An unresolvable lookup code is dropped so the events it travels with are
  // still delivered; only a structurally broken lookup rejects the envelope.
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-odd-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[{"eventId":"r1-a-7","type":"inventory.receive","code":"C1F 500","value":5}],"resultAcks":[],"lookup":{"lookupId":"lookup-10","code":"AB;C"}})",
      request, error));
  assert(!request.hasLookup);
  assert(request.events.size() == 1);
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-bad-lookup","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"await_quantity","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"lookup":{"lookupId":"","code":"0002"}})",
      request, error));

  DeviceSyncResponse quickLabelResponse;
  quickLabelResponse.requestId = "sync-label";
  quickLabelResponse.hasQuickLabels = true;
  quickLabelResponse.quickLabelRevision = 3;
  quickLabelResponse.quickLabelPresets = {"5V", "12V"};
  quickLabelResponse.hasQuickLabelPrintResult = true;
  quickLabelResponse.quickLabelPrintResult = {"r1-a-label-1", "completed", "", "Label sent"};
  const auto quickLabelJson = deviceSyncResponseJson(quickLabelResponse);
  assert(quickLabelJson.find("\"quickLabels\":{\"revision\":3") != string::npos);
  assert(quickLabelJson.find("\"quickLabelPrintResult\":{\"requestId\":\"r1-a-label-1\"") != string::npos);
  quickLabelResponse.lookupResult = {"lookup-control", "found", string("part") + '\x01'};
  quickLabelResponse.hasLookupResult = true;
  assert(deviceSyncResponseJson(quickLabelResponse).find("part\\u0001") != string::npos);
  // The scanner refuses malformed UTF-8, so each bad byte goes out as U+FFFD and valid text stays.
  quickLabelResponse.lookupResult = {"lookup-utf8", "found",
                                     string("10\xC2\xB5"
                                            "F ") +
                                         "\xC3"
                                         "A \xC0\xAF \xED\xA0\x80 \xF4\x90\x80\x80 \xE2\x82"};
  assert(deviceSyncResponseJson(quickLabelResponse)
             .find("10\xC2\xB5"
                   "F \xEF\xBF\xBD"
                   "A \xEF\xBF\xBD\xEF\xBF\xBD \xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD "
                   "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD \xEF\xBF\xBD\xEF\xBF\xBD\"") != string::npos);

  DeviceSyncResponse realisticResponse;
  realisticResponse.requestId = "Inventatory-SCANNER-R1-sync-42";
  realisticResponse.acceptedEventIds = {"Inventatory-SCANNER-R1-41"};
  realisticResponse.results.push_back({"Inventatory-SCANNER-R1-41-result", "Inventatory-SCANNER-R1-41", "", "completed",
                                       false, "10k resistor", -3, -3, 17, "R2-B4", "0002", "Quantity updated"});
  realisticResponse.hasLookupResult = true;
  realisticResponse.lookupResult = {"lookup-9", "found", "10k resistor"};
  realisticResponse.hasQuickLabels = true;
  realisticResponse.quickLabelRevision = 7;
  realisticResponse.quickLabelPresets = {"5V", "12V", "GND"};
  const auto realisticResponseJson = deviceSyncResponseJson(realisticResponse);
  assert(realisticResponseJson.size() <= kInventatoryScanResponseBodyLimit);

  DeviceSyncResponse maximumResponse;
  maximumResponse.requestId = string(96, 'R');
  maximumResponse.acceptedEventIds = {string(96, 'A'), string(96, 'B'), string(96, 'C'), string(96, 'D')};
  for (int index = 0; index < 4; ++index) {
    maximumResponse.results.push_back({string(96, static_cast<char>('0' + index)), string(96, 'E'), "",
                                       "completed_with_warning", false, string(4096, 'N'), -1, -1, 1, string(4096, 'L'),
                                       string(128, 'C'), string(4096, 'M')});
  }
  maximumResponse.hasLookupResult = true;
  maximumResponse.lookupResult = {string(96, 'U'), "found", string(4096, 'I')};
  maximumResponse.hasQuickLabels = true;
  maximumResponse.quickLabelRevision = 9;
  maximumResponse.quickLabelPresets.assign(12, string(1024, 'P'));
  maximumResponse.hasQuickLabelPrintResult = true;
  maximumResponse.quickLabelPrintResult = {string(96, 'Q'), "failed", string(1024, 'C'), string(4096, 'M')};
  const auto maximumResponseJson = deviceSyncResponseJson(maximumResponse);
  assert(maximumResponseJson.size() <= kInventatoryScanResponseBodyLimit);
  auto escapedMaximumResponse = maximumResponse;
  const string controlText(4096, '\x01');
  for (auto& result : escapedMaximumResponse.results) {
    result.itemName = controlText;
    result.location = controlText;
    result.message = controlText;
  }
  escapedMaximumResponse.lookupResult.itemName = controlText;
  escapedMaximumResponse.quickLabelPresets.assign(12, controlText);
  escapedMaximumResponse.quickLabelPrintResult.message = controlText;
  const auto escapedMaximumResponseJson = deviceSyncResponseJson(escapedMaximumResponse);
  assert(escapedMaximumResponseJson.size() <= kInventatoryScanResponseBodyLimit);
  DeviceSyncResponse exactBoundaryResponse;
  exactBoundaryResponse.requestId = "R";
  const auto exactBoundaryBase = deviceSyncResponseJson(exactBoundaryResponse);
  exactBoundaryResponse.requestId.append(kInventatoryScanResponseBodyLimit - exactBoundaryBase.size(), 'X');
  const auto exactBoundaryJson = deviceSyncResponseJson(exactBoundaryResponse);
  assert(exactBoundaryJson.size() == kInventatoryScanResponseBodyLimit);
  exactBoundaryResponse.requestId.push_back('X');
  assert(deviceSyncResponseJson(exactBoundaryResponse).size() == kInventatoryScanResponseBodyLimit + 1U);
  cout << "Scan R1 response sizes: realistic=" << realisticResponseJson.size()
       << " maximum=" << maximumResponseJson.size() << " escaped-maximum=" << escapedMaximumResponseJson.size()
       << " exact=" << exactBoundaryJson.size() << " limit=" << kInventatoryScanResponseBodyLimit << '\n';

  // The baseline accepts only protocol v1 envelopes.
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":99,"requestId":"sync-2","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[]})",
      request, error));
  assert(error == "Unsupported protocol version");
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-malformed-array","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[1],"resultAcks":[]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-malformed-ack","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[1]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-duplicate-event","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":2,"events":[{"eventId":"same","type":"inventory.adjust","code":"0002","value":1},{"eventId":"same","type":"inventory.adjust","code":"0002","value":1}],"resultAcks":[]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-missing-comma","deviceId":"r1-a","firmwareVersion":"0.1.0" "mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[]})",
      request, error));
  string deeplyNested =
      R"({"protocolVersion":1,"requestId":"sync-deep","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":0,"events":[],"resultAcks":[],"extra":)";
  deeplyNested.append(33, '[');
  deeplyNested += "0";
  deeplyNested.append(33, ']');
  deeplyNested += '}';
  assert(!parseDeviceSyncRequestJson(deeplyNested, request, error));

  // Escapes decode, nested keys are ignored, and ambiguous or truncated bodies are rejected.
  const string syncEnvelope =
      R"({"protocolVersion":1,"requestId":"sync-json","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"resultAcks":[],"events":[)";
  assert(parseDeviceSyncRequestJson(
      syncEnvelope +
          R"({"eventId":"e1","type":"inventory.adjust","code":"[)>\u001e06\u001dP718-2362-1-ND\u001dQ2\u001e\u0004","value":2}]})",
      request, error));
  assert(request.events.size() == 1);
  assert(request.events.front().value == 2);
  assert(request.events.front().code ==
         string("[)>") + '\x1e' + "06" + '\x1d' + "P718-2362-1-ND" + '\x1d' + "Q2" + '\x1e' + '\x04');
  assert(parseDeviceSyncRequestJson(
      syncEnvelope +
          R"({"eventId":"e2","type":"inventory.adjust","code":"ABC123","metadata":{"code":"ignored"},"value":1}]})",
      request, error));
  assert(request.events.front().code == "ABC123");
  assert(!parseDeviceSyncRequestJson(
      syncEnvelope + R"({"eventId":"e3","type":"inventory.adjust","code":"ABC123","code":"ambiguous","value":1}]})",
      request, error));
  assert(!parseDeviceSyncRequestJson(syncEnvelope +
                                         R"({"eventId":"e4","type":"inventory.adjust","code":"ABC123","value":1}])",
                                     request, error));

  const auto databasePath = testTempRoot() / "inventatory-device-sync-v1-test.db";
  filesystem::remove(databasePath);
  InventoryStore store;
  InventoryItem item;
  item.id = "sync-item";
  item.machineCode = "0002";
  item.partName = "10k resistor";
  item.digikeyPartNumber = "718-2362-1-ND";
  item.quantity = 5;
  item.location = "R1-A1";
  store.items().push_back(item);
  assert(store.save(databasePath));

  const auto beforeLookupQuantity = store.items().front().quantity;
  const auto foundLookup = lookupDeviceItem(databasePath, {"lookup-9", "0002"});
  assert(foundLookup.status == "found");
  assert(foundLookup.itemName == "10k resistor");
  const auto digiKeyLookup = lookupDeviceItem(databasePath, {"lookup-dk-1", "718-2362-1-ND"});
  assert(digiKeyLookup.status == "found");
  assert(digiKeyLookup.itemName == "10k resistor");
  const auto missingLookup = lookupDeviceItem(databasePath, {"lookup-10", "9999"});
  assert(missingLookup.status == "not_found");
  InventoryStore lookupSnapshot;
  assert(lookupSnapshot.load(databasePath));
  assert(lookupSnapshot.items().front().quantity == beforeLookupQuantity);

  DeviceSyncResponse lookupResponse;
  lookupResponse.requestId = "sync-lookup";
  lookupResponse.hasLookupResult = true;
  lookupResponse.lookupResult = foundLookup;
  const auto lookupJson = deviceSyncResponseJson(lookupResponse);
  assert(lookupJson.find("\"lookupId\":\"lookup-9\"") != string::npos);
  assert(lookupJson.find("\"status\":\"found\"") != string::npos);
  assert(lookupJson.find("10k resistor") != string::npos);
  lookupResponse.lookupResult = {"lookup-10", "unavailable", {}};
  const auto unavailableJson = deviceSyncResponseJson(lookupResponse);
  assert(unavailableJson.find("\"status\":\"unavailable\"") != string::npos);
  lookupResponse.lookupResult = missingLookup;
  const auto missingJson = deviceSyncResponseJson(lookupResponse);
  assert(missingJson.find("\"status\":\"not_found\"") != string::npos);

  request = {};
  assert(parseDeviceSyncRequestJson(
      R"({"protocolVersion":1,"requestId":"sync-3","deviceId":"r1-a","firmwareVersion":"0.1.0","mode":"ready","rssi":-48,"queueDepth":1,"events":[{"eventId":"r1-a-77","type":"inventory.adjust","code":"0002","value":2}],"resultAcks":[]})",
      request, error));
  DeviceSyncResponse response;
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.results.empty());
  const auto pending = loadPendingDeviceSyncEvents(databasePath);
  assert(pending.size() == 1);
  assert(pending.front().deviceId == "r1-a");

  auto candidate = store;
  DeviceQuantityRequest quantityRequest{"r1-a", pending.front().eventId, pending.front().code, pending.front().value};
  const auto quantity = applyDeviceQuantity(candidate, quantityRequest);
  assert(quantity.ok);
  DeviceSyncResult result;
  result.resultId = pending.front().eventId + "-result";
  result.eventId = pending.front().eventId;
  result.status = "completed";
  result.existing = true;
  result.itemName = quantity.item;
  result.requestedDelta = pending.front().value;
  result.appliedDelta = quantity.appliedDelta;
  result.quantity = quantity.quantity;
  result.location = "R1-A1";
  result.message = "Quantity updated";

  // An auto-printed new item needs the same identifiers as its SQLite snapshot.
  InventoryItem autoLabelItem;
  autoLabelItem.id = "auto-label-new-item";
  autoLabelItem.partName = "Auto label IC";
  autoLabelItem.category = "Integrated Circuits";
  autoLabelItem.lastUpdated = time(nullptr);
  autoLabelItem.createdAt = autoLabelItem.lastUpdated;
  candidate.items().push_back(autoLabelItem);
  assert(completeDeviceSyncEvent(candidate, databasePath, result, &store));
  const auto* finalizedAutoLabelItem = candidate.findById(autoLabelItem.id);
  assert(finalizedAutoLabelItem != nullptr);
  assert(isInventatoryId(finalizedAutoLabelItem->inventatoryId));
  assert(finalizedAutoLabelItem->machineCode.size() == 4);
  const auto autoLabelPlan = LabelPrinterService{}.buildLabelPlan(*finalizedAutoLabelItem);
  assert(autoLabelPlan.scannerHint == buildVisibleInventatoryId(*finalizedAutoLabelItem));
  assert(autoLabelPlan.barcodeHint == finalizedAutoLabelItem->machineCode);

  response = {};
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.acceptedEventIds.size() == 1);
  assert(response.results.size() == 1);
  assert(response.results.front().deviceId == "r1-a");
  assert(response.results.front().quantity == 7);
  InventoryStore reloaded;
  assert(reloaded.load(databasePath));
  assert(reloaded.findByMachineCode("0002")->quantity == 7);
  vector<InventoryCommit> eventCommits;
  assert(loadInventoryCommits(databasePath, eventCommits));
  assert(eventCommits.size() == 2);
  assert(eventCommits.front().source == "scanner");
  assert(eventCommits.front().reference == result.eventId);
  assert(eventCommits.front().parentId == eventCommits.back().id);
  const auto eventMovements = loadInventoryMovements(databasePath);
  bool foundEventMovement = false;
  for (const auto& movement : eventMovements) {
    if (movement.itemId == "sync-item" && movement.reference == result.eventId && movement.delta == 2) {
      foundEventMovement = true;
      break;
    }
  }
  assert(foundEventMovement);

  request.events.clear();
  request.resultAcks = {result.resultId};
  request.requestId = "sync-4";
  response = {};
  assert(acceptDeviceSyncEvents(databasePath, request, response, error));
  assert(response.results.empty());
  filesystem::remove(databasePath);
}

// A package from tools/sign_firmware.py in the firmware repository, signed with a throwaway P-256 key
// that was deleted after signing. Only its public key appears here.
constexpr char kScanFirmwareTestPublicKeyHex[] =
    "045c889fa6801904a1d87aa95ccd35c62e476054f348fe36a577122b1635a8e72cbd8852087d31b7174163d456b98b5c09ee769429cbb8d86576b2dba7c2a780c1";

constexpr char kScanFirmwareTestPackageHex[] =
    "49564f540100000190672e78dd33152a496e76656e7461746f72792d5363616e"
    "6e65722d5231000000000000000000007761766573686172652d657370333273"
    "332d6e616e6f00000000000000000000302e322e300000000000000000000000"
    "00000000000000000000000000000000010000007800000065419ae48dad4871"
    "c6fa28039045c1f176811e3d9fccf14d6ef53d8b48149c950000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "10c848207a226bea090193b5c3c65cdfa357755839dc3b600e8ff82777b50b5d"
    "1c84481ef8aeb744bec8416f204aee2b926e5764575f4ee76b77abc94bbe362e"
    "e900000000000000495646574944313b76657273696f6e3d302e322e303b7072"
    "6f647563743d496e76656e7461746f72792d5363616e6e65722d52313b686172"
    "64776172653d7761766573686172652d657370333273332d6e616e6f3b636f75"
    "6e7465723d313b00000102030405060708090a0b0c0d0e0f";

string bytesFromHex(const string& hex) {
  string bytes;
  for (size_t i = 0; i + 1U < hex.size(); i += 2U) {
    bytes.push_back(static_cast<char>(stoi(hex.substr(i, 2U), nullptr, 16)));
  }
  return bytes;
}

vector<ScanFirmwareKey> scanFirmwareTestKeys() {
  ScanFirmwareKey key;
  assert(scanFirmwareKeyFromHex(kScanFirmwareTestPublicKeyHex, key));
  return {key};
}

ScanFirmwarePackage parsedScanFirmwareTestPackage() {
  ScanFirmwarePackage parsed;
  string error;
  const auto package = bytesFromHex(kScanFirmwareTestPackageHex);
  assert(parseScanFirmwarePackage(package, scanFirmwareTestKeys(), parsed, error));
  return parsed;
}

void testScanFirmwarePackageChecks() {
  const auto trusted = scanFirmwareTestKeys();
  assert(trusted.size() == 1U);
  assert(trusted[0].id == "90672e78dd33152a");
  assert(trusted[0].publicKey.size() == 65U);
  ScanFirmwareKey malformed;
  assert(!scanFirmwareKeyFromHex("04", malformed));

  const auto package = bytesFromHex(kScanFirmwareTestPackageHex);
  assert(package.size() == 440U);
  const auto parsed = parsedScanFirmwareTestPackage();
  assert(parsed.version == "0.2.0");
  assert(parsed.securityCounter == 1U);
  assert(parsed.keyId == trusted[0].id);
  assert(parsed.header.size() == kScanFirmwarePackageHeaderSize);
  assert(parsed.image.size() == 120U);
  assert(parsed.imageSha256 == hexText(scanFirmwareSha256(parsed.image)));

  // Each altered copy must be refused with a reason. Header and image bytes are covered by the
  // signature or the signed image hash; the reserved byte and magic are checked before the signature.
  const auto refuses = [](const string& candidate, const vector<ScanFirmwareKey>& keys) {
    ScanFirmwarePackage rejected;
    string reason;
    return !parseScanFirmwarePackage(candidate, keys, rejected, reason) && !reason.empty();
  };
  const auto flipped = [&package](size_t offset) {
    auto copy = package;
    copy[offset] = static_cast<char>(copy[offset] ^ 0x01);
    return copy;
  };
  assert(refuses(package, {}));  // No trusted key yet.
  auto otherId = trusted[0];
  otherId.id = "0000000000000000";
  assert(refuses(package, {otherId}));
  auto otherKey = trusted[0];
  otherKey.publicKey[10] = static_cast<char>(otherKey.publicKey[10] ^ 0x01);
  assert(refuses(package, {otherKey}));
  assert(refuses(flipped(0U), trusted));    // Magic.
  assert(refuses(flipped(4U), trusted));    // Format.
  assert(refuses(flipped(80U), trusted));   // Version text, inside the signed header.
  assert(refuses(flipped(120U), trusted));  // Signed image hash.
  assert(refuses(flipped(200U), trusted));  // Reserved bytes.
  assert(refuses(flipped(300U), trusted));  // Signature.
  assert(refuses(flipped(400U), trusted));  // Image byte, so the hash no longer matches.
  assert(refuses(package.substr(0, package.size() - 1U), trusted));
  assert(refuses(package.substr(0, kScanFirmwarePackageHeaderSize), trusted));

  // The same bytes load from disk, and a missing file is refused.
  const auto directory = testTempRoot() / "inventatory-firmware-load-test";
  error_code cleanupError;
  filesystem::remove_all(directory, cleanupError);
  filesystem::create_directories(directory);
  const auto path = directory / "firmware.ota";
  {
    ofstream out(path, ios::binary);
    out.write(package.data(), static_cast<streamsize>(package.size()));
  }
  ScanFirmwarePackage loaded;
  string error;
  assert(loadScanFirmwarePackage(path, trusted, loaded, error));
  assert(loaded.imageSha256 == parsed.imageSha256);
  assert(!loadScanFirmwarePackage(directory / "missing.ota", trusted, loaded, error));
  filesystem::remove_all(directory, cleanupError);
}

void testScanFirmwareTransferProgress() {
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  auto transfer = courier.transfer();
  assert(transfer.version.empty());
  assert(transfer.imageBytes == 0);
  assert(transfer.sentBytes == 0);
  assert(!transfer.lastChunkAt);

  courier.setPackage(parsed);
  transfer = courier.transfer();
  assert(transfer.version == "0.2.0");
  assert(transfer.imageBytes == parsed.image.size());
  assert(transfer.sentBytes == 0);
  assert(!transfer.lastChunkAt);

  string body;
  ScanFirmwareChunkRequest chunk{parsed.imageSha256, 0, 16};
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == 16);
  assert(courier.transfer().lastChunkAt);
  chunk = {parsed.imageSha256, 103, 17};
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == parsed.image.size());
  chunk = {parsed.imageSha256, 0, 16};  // A retried chunk does not move the mark back.
  assert(courier.chunk(chunk, body) == 200);
  assert(courier.transfer().sentBytes == parsed.image.size());
  chunk = {parsed.imageSha256, 103, 18};  // A refused range is not progress.
  assert(courier.chunk(chunk, body) == 416);
  assert(courier.transfer().sentBytes == parsed.image.size());

  courier.recordStatus({parsed.imageSha256, "installing", "", ""});
  assert(courier.transfer().status.state == "installing");

  courier.setPackage(parsed);  // A new offer starts with no progress and no scanner report.
  transfer = courier.transfer();
  assert(transfer.sentBytes == 0);
  assert(!transfer.lastChunkAt);
  assert(transfer.status.state.empty());

  assert(ScanFirmwareCourier().transfer().version.empty());
}

void testScanFirmwareOutcomeText() {
  assert(scanFirmwareReasonText("battery_low") == "its battery is too low");
  assert(scanFirmwareReasonText("bad_signature") == "bad signature");
  assert(scanFirmwareReasonText("").empty());
  assert(scanFirmwareOutcomeText("installed", "0.2.0", "") == "The scanner now has version 0.2.0");
  assert(scanFirmwareOutcomeText("declined", "0.2.0", "") == "The scanner didn't take version 0.2.0");
  assert(scanFirmwareOutcomeText("failed", "0.2.0", "battery_low") ==
         "The scanner couldn't install version 0.2.0: its battery is too low");
  assert(scanFirmwareOutcomeText("failed", "0.2.0", "") == "The scanner couldn't install version 0.2.0");
  assert(scanFirmwareOutcomeText("installing", "0.2.0", "").empty());
}

void testScanFirmwareCourierAnswers() {
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  string body;
  ScanFirmwareOfferRequest request{kScanFirmwareProduct, kScanFirmwareHardware, "0.1.0", 1};
  assert(courier.offer(request, body) == 200);
  assert(body == R"({"available":false})");
  assert(!courier.offersTo("0.1.0"));

  courier.setPackage(parsed);
  assert(courier.packageVersion() == "0.2.0");
  assert(courier.offersTo("0.1.0"));
  assert(!courier.offersTo("0.2.0"));  // Same version: nothing waits.
  assert(!courier.offersTo("0.3.0"));  // Newer scanner: nothing waits.

  assert(courier.offer(request, body) == 200);
  assert(body == scanFirmwareOfferJson(hexText(parsed.header)));
  assert(body.rfind(R"({"available":true,"package":")", 0) == 0);
  request.version = "0.2.0";
  assert(courier.offer(request, body) == 200);
  assert(body == R"({"available":false})");
  request.version = "0.1.0";
  request.product = "Inventatory-Scanner-R2";
  assert(courier.offer(request, body) == 200);
  assert(body == R"({"available":false})");
  request.product = kScanFirmwareProduct;
  request.securityCounter = 2;  // The scanner's minimum is above this package's counter.
  assert(courier.offer(request, body) == 200);
  assert(body == R"({"available":false})");

  ScanFirmwareChunkRequest chunk{parsed.imageSha256, 0, 16};
  assert(courier.chunk(chunk, body) == 200);
  assert(body == parsed.image.substr(0, 16));
  chunk = {parsed.imageSha256, 103, 17};
  assert(courier.chunk(chunk, body) == 200);
  assert(body == parsed.image.substr(103));
  chunk = {parsed.imageSha256, 103, 18};
  assert(courier.chunk(chunk, body) == 416);
  assert(body == R"({"error":"bad_range"})");
  chunk = {parsed.imageSha256, 0, 0};
  assert(courier.chunk(chunk, body) == 416);
  chunk = {parsed.imageSha256, 0, kScanFirmwareChunkLimit + 1U};
  assert(courier.chunk(chunk, body) == 416);
  chunk = {string(64U, '0'), 0, 16};
  assert(courier.chunk(chunk, body) == 404);
  assert(body == R"({"error":"no_offer"})");

  ScanFirmwareStatusReport report{parsed.imageSha256, "installed", "", ""};
  courier.recordStatus(report);
  assert(courier.lastStatus().state == "installed");

  // Without a package there is nothing to offer or send.
  ScanFirmwareCourier empty;
  assert(empty.packageVersion().empty());
  assert(!empty.offersTo("0.1.0"));
  chunk = {parsed.imageSha256, 0, 16};
  assert(empty.chunk(chunk, body) == 404);
}

void testScanFirmwareRequestJson() {
  ScanFirmwareOfferRequest offer;
  string error;
  assert(parseScanFirmwareOfferJson(
      R"({"product":"Inventatory-Scanner-R1","hardware":"waveshare-esp32s3-nano","version":"0.1.0","securityCounter":1,"keyIds":["90672e78dd33152a"]})",
      offer, error));
  assert(offer.product == kScanFirmwareProduct);
  assert(offer.version == "0.1.0");
  assert(offer.securityCounter == 1U);
  assert(!parseScanFirmwareOfferJson(R"({"product":"Inventatory-Scanner-R1"})", offer, error));

  ScanFirmwareChunkRequest chunk;
  assert(parseScanFirmwareChunkJson(R"({"imageSha256":"00","offset":8192,"length":8192})", chunk, error));
  assert(chunk.offset == 8192U);
  assert(chunk.length == 8192U);
  assert(!parseScanFirmwareChunkJson(R"({"imageSha256":"00","offset":-1,"length":1})", chunk, error));

  ScanFirmwareStatusReport report;
  assert(
      parseScanFirmwareStatusJson(R"({"imageSha256":"00","state":"failed","error":"OTA-01","reason":"bad_signature"})",
                                  report, error));
  assert(report.state == "failed");
  assert(report.error == "OTA-01");
  assert(report.reason == "bad_signature");
  assert(!parseScanFirmwareStatusJson(R"({"state":"failed"})", report, error));

  // The sync answer carries the hint only when an offer waits.
  DeviceSyncResponse sync;
  sync.requestId = "offer-check";
  assert(deviceSyncResponseJson(sync).find("firmwareOffer") == string::npos);
  sync.firmwareOffer = true;
  assert(deviceSyncResponseJson(sync).find("\"firmwareOffer\":true") != string::npos);
}

// The firmware route authenticates like the sync route, and each answer carries a MAC for its exact body.
void testScanFirmwareRoutesAuthenticated() {
  const auto stateDirectory = testTempRoot() / "inventatory-firmware-route-test";
  error_code cleanupError;
  filesystem::remove_all(stateDirectory, cleanupError);
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const string deviceId = "r1-firmware";
  const auto parsed = parsedScanFirmwareTestPackage();
  ScanFirmwareCourier courier;
  courier.setPackage(parsed);
  LocalHttpServer server;
  server.setFirmwareCourier(&courier);
  server.setDeviceCredentials(deviceId, token, stateDirectory / "replay.state");
  assert(server.start(freeScannerTestPort(),
                      [](const DeviceSyncRequest&, DeviceSyncResponse&, string&) { return false; }));
  const auto port = server.port();

  const auto signedRequest = [&](uint64_t counter, const string& route, const string& body) {
    const auto path = "/api/v1/device/firmware/" + route;
    ostringstream request;
    request << "POST " << path << " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n";
    request << "Content-Length: " << body.size() << "\r\n";
    request << "X-Inventatory-Protocol: " << kInventatoryScanTransportProtocolVersion << "\r\n";
    request << "X-Inventatory-Device: " << deviceId << "\r\n";
    request << "X-Inventatory-Counter: " << counter << "\r\n";
    request << "X-Inventatory-Mac: " << deviceRequestMac(token, "POST", path, deviceId, counter, body) << "\r\n\r\n";
    request << body;
    return request.str();
  };
  const auto bodyOf = [](const string& response) { return response.substr(response.find("\r\n\r\n") + 4U); };
  const string offerBody =
      R"({"product":"Inventatory-Scanner-R1","hardware":"waveshare-esp32s3-nano","version":"0.1.0","securityCounter":1,"keyIds":["90672e78dd33152a"]})";

  // Unsigned: refused before the courier is asked.
  const auto unsignedOffer =
      sendLocalHttpRequest(port, "POST /api/v1/device/firmware/offer HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " +
                                     to_string(offerBody.size()) + "\r\n\r\n" + offerBody);
  assert(unsignedOffer.rfind("HTTP/1.1 401 Unauthorized", 0) == 0);

  // Signed offer: the package header comes back with a MAC over its body.
  const auto offer = sendLocalHttpRequest(port, signedRequest(1, "offer", offerBody));
  assert(offer.rfind("HTTP/1.1 200 OK", 0) == 0);
  const auto offerAnswer = bodyOf(offer);
  assert(offerAnswer == scanFirmwareOfferJson(hexText(parsed.header)));
  assert(offer.find("X-Inventatory-Mac: " + deviceResponseMac(token, 1, 200, offerAnswer)) != string::npos);

  // Signed chunk: raw image bytes, octet-stream, MAC over the raw bytes.
  const string chunkBody = R"({"imageSha256":")" + parsed.imageSha256 + R"(","offset":0,"length":16})";
  const auto chunk = sendLocalHttpRequest(port, signedRequest(2, "chunk", chunkBody));
  assert(chunk.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(chunk.find("Content-Type: application/octet-stream") != string::npos);
  const auto chunkAnswer = bodyOf(chunk);
  assert(chunkAnswer == parsed.image.substr(0, 16));
  assert(chunk.find("X-Inventatory-Mac: " + deviceResponseMac(token, 2, 200, chunkAnswer)) != string::npos);

  // A replayed counter is refused.
  assert(sendLocalHttpRequest(port, signedRequest(2, "chunk", chunkBody)).rfind("HTTP/1.1 409 Conflict", 0) == 0);

  // A chunk outside the image is refused with bad_range, and its counter is still spent.
  const string badRange = R"({"imageSha256":")" + parsed.imageSha256 + R"(","offset":103,"length":18})";
  assert(
      sendLocalHttpRequest(port, signedRequest(3, "chunk", badRange)).rfind("HTTP/1.1 416 Range Not Satisfiable", 0) ==
      0);

  // Status reports are recorded, and the answer is an empty object.
  const string statusBody = R"({"imageSha256":")" + parsed.imageSha256 +
                            R"(","state":"installing","error":"","reason":""})";
  const auto status = sendLocalHttpRequest(port, signedRequest(4, "status", statusBody));
  assert(status.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(bodyOf(status) == "{}");
  assert(courier.lastStatus().state == "installing");

  // An unknown firmware route is an authenticated 404.
  assert(sendLocalHttpRequest(port, signedRequest(5, "unknown", "{}")).rfind("HTTP/1.1 404 Not Found", 0) == 0);
  server.stop();
  filesystem::remove_all(stateDirectory, cleanupError);
}

// The scanner deletes a scan when the app says that it has it.
void testAScanThatCannotBeWrittenIsNotAccepted() {
  const auto database = testTempRoot() / "scan-refused.db";
  InventoryStore store;
  store.items() = {mergeTestItem("part", "Part", 5)};
  ensureInventoryIdentifiers(store.items());
  assert(store.save(database));
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "sync";
  request.deviceId = "device-a";
  request.events = {{"scan-1", "inventory.adjust", "0001", 1, ""}, {"scan-2", "inventory.adjust", "0001", 1, ""}};
  DeviceSyncResponse response;
  string error;
  {
    const FailingStatement secondRefused("INTO inventatory_device_events", 2);
    assert(!acceptDeviceSyncEvents(database, request, response, error));
    assert(secondRefused.happened());
  }
  assert(loadPendingDeviceSyncEvents(database).empty());
}

// A second scanner that knows the code of the paired one still is not the paired one.
void testAnotherScannerWithTheSameCodeIsRefused() {
  const string token = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  const auto body = [](const string& device) {
    return R"({"protocolVersion":1,"requestId":"sync","deviceId":")" + device +
           R"(","firmwareVersion":"0.1.0","mode":"ready","rssi":-40,"queueDepth":0,"events":[],"resultAcks":[]})";
  };
  atomic<int> calls{0};
  LocalHttpServer server;
  server.setDeviceCredentials("r1-paired", token, testTempRoot() / "another-scanner.state");
  assert(
      server.start(freeScannerTestPort(), [&](const DeviceSyncRequest& request, DeviceSyncResponse& response, string&) {
        ++calls;
        response.requestId = request.requestId;
        return true;
      }));
  const auto refused = sendLocalHttpRequest(server.port(), signedSyncRequest(token, "r1-other", 1, body("r1-other")));
  assert(refused.rfind("HTTP/1.1 400 Bad Request", 0) == 0);
  assert(calls == 0);
  const auto served = sendLocalHttpRequest(server.port(), signedSyncRequest(token, "r1-paired", 2, body("r1-paired")));
  assert(served.rfind("HTTP/1.1 200 OK", 0) == 0);
  assert(calls == 1);
  server.stop();
}

// After a restore the scanner still has two scans that nobody has checked. It says so, and has nothing to
// send right now. The hold stays until they are gone.
void testTheHoldStaysWhileTheScannerHasScansLeft() {
  ScanInboxFixture fixture("hold-stays");
  assert(holdDeviceScansForReview(fixture.path));
  fixture.request.queueDepth = 2;
  fixture.sync({});
  fixture.sync({{"scan-1", "inventory.adjust", "0001", 3, ""}});
  assert(loadPendingDeviceSyncEvents(fixture.path).empty());
}

void testAReceiptStopsAtTheLargestCount() {
  ScanInboxFixture fixture("receive-largest");
  fixture.sync({{"scan-1", "inventory.receive", "0001", numeric_limits<int>::max(), ""}});
  fixture.applyNext();
  assert(diskQuantity(fixture.path, "part") == numeric_limits<int>::max());
}

// The part came from TME. A bag from DigiKey with the same number adds pieces, but the details of the part
// stay those of TME.
void testABagOfAnotherStoreDoesNotReplaceTheDetails() {
  const auto path = testTempRoot() / "bag-other-store.db";
  InventoryStore saved;
  auto part = mergeTestItem("part", "Part", 5);
  part.digikeyPartNumber = "445-15749-1-ND";
  part.syncStatus = "needs_metadata";
  part.vendorMetadata.provider = "tme";
  part.vendorMetadata.providerProductNumber = "MLZ2012";
  saved.items() = {part};
  ensureInventoryIdentifiers(saved.items());
  reconcileRackAssignments(saved);
  assert(saved.save(path));
  assert(ensureInventoryCommitHistory(path, saved));
  assert(saved.load(path));
  auto live = saved;
  DeviceSyncRequest request;
  request.protocolVersion = 1;
  request.requestId = "sync";
  request.deviceId = "device-a";
  request.events = {{"scan-1", "inventory.receive", digiKeyBagCode("445-15749-1-ND", "MLZ2012M3R3HT000"), 2, ""}};
  DeviceSyncResponse response;
  string error;
  assert(acceptDeviceSyncEvents(path, request, response, error));
  ScannerRetryState retry;
  const auto step = runScannerEventStep(path, live, &saved, retry, chrono::steady_clock::now(), 1);
  assert(step.outcome == ScannerEventOutcome::Committed);
  assert(step.committed.items().size() == 1);
  assert(step.committed.items().front().quantity == 7);
  assert(step.followUp.digiKeyProductNumber.empty());
}

}  // namespace

// The scanner tests, in run order. See support/TestRegistry.h.
void inventatory_test::registerScannerTests(TestList& tests) {
#ifndef _WIN32
  tests.add("scanner", "LinuxMdnsRefusesNonPrivateInterfaces", testLinuxMdnsRefusesNonPrivateInterfaces);
#endif
  tests.add("scanner", "ScannerCommitCountsChangesFromStoredParent", testScannerCommitCountsChangesFromStoredParent);
  tests.add("scanner", "ScannerEventWaitsForFailedSave", testScannerEventWaitsForFailedSave);
  tests.add("scanner", "InventoryRetryDeadline", testInventoryRetryDeadline);
  tests.add("scanner", "InventorySaverRetriesAnEdit", testInventorySaverRetriesAnEdit);
  tests.add("scanner", "InventorySaverStopsWhenRetryingCannotHelp", testInventorySaverStopsWhenRetryingCannotHelp);
  tests.add("scanner", "InventorySaverStartsOver", testInventorySaverStartsOver);
  tests.add("scanner", "InventorySaverTakesAChangeBack", testInventorySaverTakesAChangeBack);
  tests.add("scanner", "StocktakeCountsGoInOnce", testStocktakeCountsGoInOnce);
  tests.add("scanner", "InventorySaverKeepsTheBuildMark", testInventorySaverKeepsTheBuildMark);
  tests.add("scanner", "InventoryLockAndRecovery", testInventoryLockAndRecovery);
  tests.add("scanner", "BuildSavesStockAndProjectTogether", testBuildSavesStockAndProjectTogether);
  tests.add("scanner", "InventoryFullDiskRetry", testInventoryFullDiskRetry);
  tests.add("scanner", "InventoryReplacementDuringRetry", testInventoryReplacementDuringRetry);
  tests.add("scanner", "ScannerEventDiscardedEditKeepsScan", testScannerEventDiscardedEditKeepsScan);
  tests.add("scanner", "ScannerRetryRunsWhenBackOffEnds", testScannerRetryRunsWhenBackOffEnds);
  tests.add("scanner", "ScannerRetryDelayRestartsInNewWorkspace", testScannerRetryDelayRestartsInNewWorkspace);
  tests.add("scanner", "SameNamePartsGetADetail", testSameNamePartsGetADetail);
  tests.add("scanner", "ScannerNamesSameNamePartsApart", testScannerNamesSameNamePartsApart);
  tests.add("scanner", "ScannerEventPlanWritesNothing", testScannerEventPlanWritesNothing);
  tests.add("scanner", "InventorySaveRetryRecordsChangeOnce", testInventorySaveRetryRecordsChangeOnce);
  tests.add("scanner", "ScannerReceiveResultsAndLookups", testScannerReceiveResultsAndLookups);
  tests.add("scanner", "ScannerPreviewNamesTheAdjustedPart", testScannerPreviewNamesTheAdjustedPart);
  tests.add("scanner", "ScannerLongNameLookupReadsOneRow", testScannerLongNameLookupReadsOneRow);
  tests.add("scanner", "ScannerRetriedResultSurvivesOldAcknowledgment",
            testScannerRetriedResultSurvivesOldAcknowledgment);
  tests.add("scanner", "ScannerRepeatedScanAppliesOnce", testScannerRepeatedScanAppliesOnce);
  tests.add("scanner", "ScannerBatchStopsAtRefusedScan", testScannerBatchStopsAtRefusedScan);
  tests.add("scanner", "ScannerPendingAgeIgnoresUnseenResults", testScannerPendingAgeIgnoresUnseenResults);
  tests.add("scanner", "ScannerLeftoverScansWaitForReview", testScannerLeftoverScansWaitForReview);
  tests.add("scanner", "RestoreHoldsScansAlreadyWaiting", testRestoreHoldsScansAlreadyWaiting);
  tests.add("scanner", "DeviceQuantityDeltaClamping", testDeviceQuantityDeltaClamping);
  tests.add("scanner", "ScanConfigSaveAndLoad", testScanConfigSaveAndLoad);
  tests.add("scanner", "HttpWorkspaceIsolationAndPortSelection", testHttpWorkspaceIsolationAndPortSelection);
  tests.add("scanner", "DeviceQuantityAdjustments", testDeviceQuantityAdjustments);
  tests.add("scanner", "DeviceSyncRequestParsing", testDeviceSyncRequestParsing);
  tests.add("scanner", "ScannerHttpNegativeCases", testScannerHttpNegativeCases);
  tests.add("scanner", "FirmwarePackageChecks", testScanFirmwarePackageChecks);
  tests.add("scanner", "FirmwareCourierAnswers", testScanFirmwareCourierAnswers);
  tests.add("scanner", "FirmwareTransferProgress", testScanFirmwareTransferProgress);
  tests.add("scanner", "FirmwareOutcomeText", testScanFirmwareOutcomeText);
  tests.add("scanner", "FirmwareRequestJson", testScanFirmwareRequestJson);
  tests.add("scanner", "FirmwareRoutesAuthenticated", testScanFirmwareRoutesAuthenticated);
#ifndef _WIN32
  tests.add("scanner", "ScannerServerSurvivesSignals", testScannerServerSurvivesSignals);
#endif
  tests.add("scanner", "DeviceSyncRetryBackoff", testDeviceSyncRetryBackoff);
  tests.add("scanner", "PendingDeviceEventsKeepArrivalOrder", testPendingDeviceEventsKeepArrivalOrder);
  tests.add("scanner", "ScannerCredentialResolution", testScannerCredentialResolution);
  tests.add("scanner", "ScannerCredentialStorage", testScannerCredentialStorage);
  tests.add("scanner", "AScanThatCannotBeWrittenIsNotAccepted", testAScanThatCannotBeWrittenIsNotAccepted);
  tests.add("scanner", "AnotherScannerWithTheSameCodeIsRefused", testAnotherScannerWithTheSameCodeIsRefused);
  tests.add("scanner", "TheHoldStaysWhileTheScannerHasScansLeft", testTheHoldStaysWhileTheScannerHasScansLeft);
  tests.add("scanner", "AReceiptStopsAtTheLargestCount", testAReceiptStopsAtTheLargestCount);
  tests.add("scanner", "ABagOfAnotherStoreDoesNotReplaceTheDetails", testABagOfAnotherStoreDoesNotReplaceTheDetails);
}
