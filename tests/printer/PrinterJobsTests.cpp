// SPDX-FileCopyrightText: 2026 Paweł Kwiatkowski
// SPDX-License-Identifier: GPL-3.0-only

// The printer queue, with a stand-in for the printer.

#include "app/labels/PrinterJobs.h"
#include "support/TestRegistry.h"
#include "support/TestSupport.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace inventatory;
using namespace inventatory_test;
using namespace std;

namespace {

// A printer that keeps every job until the test lets it go. The state is shared, since a job that
// PrinterJobs has let go of may end after the test.
class HeldPrinter {
 public:
  PrinterJobs::Run run() const {
    return [state = state_](const PrinterJob& job) {
      unique_lock<mutex> lock(state->mutex);
      state->started.push_back(job.text);
      state->changed.notify_all();
      state->changed.wait(lock, [&] { return state->released > 0; });
      --state->released;
      ++state->ended;
      state->changed.notify_all();
      if (job.text == "throws") throw runtime_error("printer");
      PrinterJobResult result;
      result.success = true;
      return result;
    };
  }
  void waitUntilStarted(size_t count) const {
    unique_lock<mutex> lock(state_->mutex);
    assert(state_->changed.wait_for(lock, chrono::seconds(10), [&] { return state_->started.size() >= count; }));
  }
  // Lets one job end and waits until its thread is past the printer.
  void release() const {
    unique_lock<mutex> lock(state_->mutex);
    const auto ended = state_->ended;
    ++state_->released;
    state_->changed.notify_all();
    assert(state_->changed.wait_for(lock, chrono::seconds(10), [&] { return state_->ended > ended; }));
  }
  vector<string> started() const {
    lock_guard<mutex> lock(state_->mutex);
    return state_->started;
  }

 private:
  struct State {
    std::mutex mutex;
    condition_variable changed;
    vector<string> started;
    int released = 0;
    int ended = 0;
  };
  shared_ptr<State> state_ = make_shared<State>();
};

PrinterJob wireJob(const string& text, WorkspaceGeneration generation = 1) {
  PrinterJob job;
  job.kind = PrinterJobKind::PrintWire;
  job.workspaceGeneration = generation;
  job.text = text;
  return job;
}

// The worker publishes its result just after the printer returns.
PrinterJobResult takeResult(PrinterJobs& jobs) {
  const auto deadline = chrono::steady_clock::now() + chrono::seconds(10);
  while (chrono::steady_clock::now() < deadline) {
    if (auto finished = jobs.takeFinished()) return move(*finished);
    this_thread::sleep_for(chrono::milliseconds(1));
  }
  assert(false && "the printer job did not end");
  return {};
}

void testPrinterJobsRunOneAtATime() {
  HeldPrinter printer;
  PrinterJobs jobs(printer.run());
  assert(!jobs.running());
  assert(!jobs.takeFinished());
  assert(jobs.add(wireJob("first")));
  assert(jobs.add(wireJob("old folder", 7)));
  assert(jobs.add(wireJob("old folder", 7)));
  assert(jobs.add(wireJob("second")));
  assert(!jobs.running());  // add() alone starts nothing

  jobs.startNext(1);
  jobs.startNext(1);
  printer.waitUntilStarted(1);
  assert(jobs.running());
  assert(!jobs.takeFinished());
  assert(printer.started() == vector<string>{"first"});

  printer.release();
  const auto first = takeResult(jobs);
  assert(first.success);
  assert(first.job.text == "first");
  assert(!jobs.running());

  // The jobs from another workspace are skipped.
  jobs.startNext(1);
  printer.waitUntilStarted(2);
  assert(printer.started() == vector<string>{"first", "second"});
  printer.release();
  assert(takeResult(jobs).job.text == "second");
  jobs.startNext(1);
  assert(!jobs.running());
}

void testPrinterJobsQueueLimitAndRefresh() {
  HeldPrinter printer;
  PrinterJobs jobs(printer.run());
  PrinterJob refresh;
  refresh.kind = PrinterJobKind::Refresh;
  refresh.workspaceGeneration = 1;
  assert(!jobs.refreshPending(1));
  assert(jobs.add(refresh));
  assert(jobs.refreshPending(1));
  assert(!jobs.refreshPending(2));
  jobs.startNext(1);
  printer.waitUntilStarted(1);
  assert(jobs.refreshPending(1));  // still true while it runs
  for (size_t index = 0; index < PrinterJobs::kQueueLimit; ++index) assert(jobs.add(wireJob("label")));
  assert(!jobs.add(wireJob("one too many")));
  printer.release();
  takeResult(jobs);
  assert(!jobs.refreshPending(1));
}

// The folder changes while a label prints: its late result must not reach the next folder.
void testPrinterJobsStopLetsGoOfTheRunningJob() {
  HeldPrinter printer;
  PrinterJobs jobs(printer.run());
  assert(jobs.add(wireJob("running")));
  assert(jobs.add(wireJob("waiting")));
  jobs.startNext(1);
  printer.waitUntilStarted(1);
  auto stopped = jobs.stop();
  assert(!stopped.finished);
  assert(stopped.interrupted);
  assert(stopped.interrupted->text == "running");
  assert(!jobs.running());
  jobs.startNext(1);
  assert(!jobs.running());  // the waiting job is gone too

  assert(jobs.add(wireJob("next folder", 2)));
  jobs.startNext(2);
  printer.waitUntilStarted(2);
  printer.release();
  printer.release();
  assert(takeResult(jobs).job.text == "next folder");
  assert(!jobs.running());
  assert(!jobs.takeFinished());

  // A job that had ended before stop() is handed back, so it can still be logged. Its thread needs
  // a moment to publish the result, so a stop() that came too early is tried again.
  for (int attempt = 1; attempt <= 20 && !stopped.finished; ++attempt) {
    assert(jobs.add(wireJob("ended", 2)));
    jobs.startNext(2);
    printer.release();
    this_thread::sleep_for(chrono::milliseconds(10 * attempt));
    stopped = jobs.stop();
    assert(stopped.finished.has_value() != stopped.interrupted.has_value());
  }
  assert(stopped.finished);
  assert(stopped.finished->job.text == "ended");
  stopped = jobs.stop();
  assert(!stopped.finished);
  assert(!stopped.interrupted);
}

void testPrinterJobThatThrowsStillEnds() {
  HeldPrinter printer;
  PrinterJobs jobs(printer.run());
  assert(jobs.add(wireJob("throws")));
  jobs.startNext(1);
  printer.release();
  const auto result = takeResult(jobs);
  assert(!result.success);
  assert(result.job.text == "throws");
  assert(result.error == "Printer operation failed unexpectedly");
}

}  // namespace

void inventatory_test::registerPrinterTests(TestList& tests) {
  tests.add("printer", "PrinterJobsRunOneAtATime", testPrinterJobsRunOneAtATime);
  tests.add("printer", "PrinterJobsQueueLimitAndRefresh", testPrinterJobsQueueLimitAndRefresh);
  tests.add("printer", "PrinterJobsStopLetsGoOfTheRunningJob", testPrinterJobsStopLetsGoOfTheRunningJob);
  tests.add("printer", "PrinterJobThatThrowsStillEnds", testPrinterJobThatThrowsStillEnds);
}
