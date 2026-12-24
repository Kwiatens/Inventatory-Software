// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// What the app decides around the open folder.

// TestSupport.h comes first: it keeps assert() active in Release builds.
#include "support/TestSupport.h"
#include "support/TestRegistry.h"

#include "app/labels/QuickLabelPrint.h"
#include "app/shell/AppBootstrap.h"
#include "app/workspace/WorkspaceContext.h"

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

void testWorkspaceGenerationAndQuickLabelCache() {
  const auto first = advanceWorkspaceGeneration(0);
  const auto second = advanceWorkspaceGeneration(first);
  assert(first != 0);
  assert(second != first);
  const auto firstAgain = advanceWorkspaceGeneration(0);
  assert(firstAgain == first);
  assert(workspaceGenerationMatches(first, firstAgain));
  assert(!workspaceGenerationMatches(second, first));
  assert(!workspaceGenerationMatches(0, first));
  assert(advanceWorkspaceGeneration(numeric_limits<WorkspaceGeneration>::max()) == 1);
  QuickLabelPrintCacheIdentity labelIdentity;
  labelIdentity.request = {"request-1", 2, 3};
  labelIdentity.deviceId = "r1-a";
  labelIdentity.labelText = "GND";
  labelIdentity.workspaceGeneration = first;
  const auto sameLabelIdentity = labelIdentity;
  assert(quickLabelPrintCacheIdentityMatches(labelIdentity, sameLabelIdentity));
  auto changedLabelDevice = labelIdentity;
  changedLabelDevice.deviceId = "r1-b";
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelDevice));
  auto changedLabelRevision = labelIdentity;
  changedLabelRevision.request.revision = 4;
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelRevision));
  auto changedLabelPayload = labelIdentity;
  changedLabelPayload.request.presetIndex = 3;
  changedLabelPayload.labelText = "VCC";
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelPayload));
  auto changedLabelWorkspace = labelIdentity;
  changedLabelWorkspace.workspaceGeneration = second;
  assert(!quickLabelPrintCacheIdentityMatches(labelIdentity, changedLabelWorkspace));
}

void testOnboardingRequired() {
assert(onboardingRequired(false, false, 0));
assert(onboardingRequired(false, true, 0));
assert(!onboardingRequired(false, true, 1));
assert(!onboardingRequired(true, false, 0));
}

}  // namespace

void inventatory_test::registerAppTests(TestList& tests) {
  tests.add("app", "WorkspaceGenerationAndQuickLabelCache", testWorkspaceGenerationAndQuickLabelCache);
  tests.add("app", "OnboardingRequired", testOnboardingRequired);
}
