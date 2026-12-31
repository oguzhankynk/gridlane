// The end of a run, with the demonstrator's real programs: whoever leaves,
// however it leaves, the other processes end too, with the right exit code.
// Where the moment of leaving matters, this test plays the other side itself.

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gridlane_control_coordinator/interfaces/control.hpp>
#include <gridlane_control_worker/interfaces/control.hpp>
#include <memory>
#include <optional>
#include <pushseg/pushseg.hpp>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <mqueue.h>
#include <spawn.h>
#include <unistd.h>

#include "control_channel.hpp"

namespace gridlane::grayscott {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace cm = gridlane::control::coordinator;
namespace ci = cm::control;
namespace wm = gridlane::control::worker;
namespace wi = wm::control;

constexpr auto kPatience = 30s;                  // far more than a slow, busy machine needs
constexpr std::uint32_t kEndless = 4000000000U;  // steps: the run never ends by itself

bool eventually(const std::function<bool()>& condition) {
  const auto deadline = Clock::now() + kPatience;
  while (!condition()) {
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

// A child process. Killed, if it still runs, when the object goes away.
class Process {
public:
  Process(const std::string& program, std::vector<std::string> args, std::string log)
      : log_(std::move(log)) {
    args.insert(args.begin(), std::string(GRIDLANE_APPS_DIR) + "/" + program);
    std::vector<char*> argv;
    for (auto& a : args) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    posix_spawn_file_actions_t files;
    ::posix_spawn_file_actions_init(&files);
    ::posix_spawn_file_actions_addopen(
        &files, STDOUT_FILENO, log_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ::posix_spawn_file_actions_adddup2(&files, STDOUT_FILENO, STDERR_FILENO);
    if (::posix_spawn(&pid_, argv[0], &files, nullptr, argv.data(), environ) != 0) {
      pid_ = -1;
    }
    ::posix_spawn_file_actions_destroy(&files);
  }
  ~Process() {
    kill();
  }
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;
  Process(Process&&) = delete;
  Process& operator=(Process&&) = delete;

  // The exit code; empty while the process runs, -1 if it did not exit normally.
  std::optional<int> exit_code() {
    int status = 0;
    if (!code_ && ::waitpid(pid_, &status, WNOHANG) != 0) {
      code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    return code_;
  }
  // Waits for the end. Empty if the process hangs.
  std::optional<int> wait_exit() {
    (void)eventually([this] { return exit_code().has_value(); });
    return code_;
  }
  // As a crash: no destructor runs. Also collects the process: until then it
  // still exists for the others.
  void kill() {
    if (!exit_code()) {
      ::kill(pid_, SIGKILL);
      (void)::waitpid(pid_, nullptr, 0);
      code_ = -1;
    }
  }
  std::string log() const {
    std::ostringstream text;
    text << std::ifstream(log_).rdbuf();
    return text.str();
  }
  bool wait_log(const std::string& text) const {
    return eventually([&] { return log().find(text) != std::string::npos; });
  }

private:
  std::string log_;
  pid_t pid_ = -1;
  std::optional<int> code_;
};

struct CoordinatorInbox final : ci::Handler {
  void onVersionReplyReceived(const cm::VersionReply& /*m*/) noexcept override {}
  void onPhaseDoneReceived(const cm::PhaseDone& /*m*/) noexcept override {
    ++phases;
  }
  void onProgressReceived(const cm::Progress& /*m*/) noexcept override {}
  void onHeartbeatAckReceived(const cm::HeartbeatAck& /*m*/) noexcept override {}
  void onResultSummaryReceived(const cm::ResultSummary& /*m*/) noexcept override {
    ++results;
  }
  int phases = 0;
  int results = 0;
};

struct WorkerInbox final : wi::Handler {
  void onVersionQueryReceived(const wm::VersionQuery& m) noexcept override {
    query = m;
  }
  void onJobStartReceived(const wm::JobStart& m) noexcept override {
    job = m;
  }
  void onPhaseStartReceived(const wm::PhaseStart& /*m*/) noexcept override {}
  void onHeartbeatReceived(const wm::Heartbeat& /*m*/) noexcept override {}
  void onShutdownReceived(const wm::Shutdown& m) noexcept override {
    shutdown = m;
  }
  std::optional<wm::VersionQuery> query;
  std::optional<wm::JobStart> job;
  std::optional<wm::Shutdown> shutdown;
};

using CoordinatorChannel =
    ControlChannel<ci::Endpoint, ci::Link<glue::PairringTransport>, CoordinatorInbox>;
using WorkerChannel = ControlChannel<wi::Endpoint, wi::Link<glue::PairringTransport>, WorkerInbox>;

// Serves `ch` until `arrived()` holds.
template <typename Channel>
bool pump(Channel& ch, const std::function<bool()>& arrived) {
  return eventually([&] {
    (void)ch.poll();
    if (ch.established()) {
      (void)ch.receive();
    }
    return arrived();
  });
}

class ShutdownTest : public ::testing::TestWithParam<std::string> {
protected:
  void SetUp() override {
    std::string name = (std::filesystem::temp_directory_path() / "gridlane-XXXXXX").string();
    ASSERT_NE(::mkdtemp(name.data()), nullptr);
    dir_ = name;
    // Names and a loopback address of its own: ctest runs tests in parallel.
    const auto pid = static_cast<unsigned>(::getpid());
    prefix_ = "gridlane-end-" + std::to_string(pid);
    const std::string address = "127." + std::to_string(64 + (pid >> 16U) % 64) + "." +
                                std::to_string((pid >> 8U) % 256) + "." +
                                std::to_string(pid % 256) + ":";
    std::ofstream(system()) << "[apps]\ncoordinator = 1\nworker = 2\n"
                            << "[node.0]\ntcp = " << address << "30100\nshm =\n"
                            << "[node.1]\ntcp = " << address << "30200\nshm =\n"
                            << "[links]\ndefault = " << GetParam() << "\n"
                            << "[backend.shm]\nname_prefix = /" << prefix_ << "\n";
    cfg_ = pushseg::Config::load(system());
  }
  void TearDown() override {
    // What killed processes left behind.
    for (const char* id : {"0.1.0", "0.2.0", "1.2.0"}) {
      (void)::mq_unlink(("/" + prefix_ + ".e." + id).c_str());
    }
    std::vector<std::filesystem::path> stale;
    for (const auto& e : std::filesystem::directory_iterator("/dev/shm")) {
      if (e.path().filename().string().rfind(prefix_ + ".", 0) == 0) {
        stale.push_back(e.path());
      }
    }
    std::error_code ignored;
    for (const auto& p : stale) {
      std::filesystem::remove(p, ignored);
    }
    std::filesystem::remove_all(dir_, ignored);
  }

  std::string system() const {
    return dir_ + "/system.conf";
  }
  std::unique_ptr<Process> worker(const std::string& layout, int node) {
    const std::string n = std::to_string(node);
    return std::make_unique<Process>(
        "gridlane_worker",
        std::vector<std::string>{"--system", system(), "--layout", layout, "--node", n},
        dir_ + "/worker-" + n + ".log");
  }
  std::unique_ptr<Process> coordinator(const std::string& layout,
                                       const std::vector<std::string>& more) {
    std::vector<std::string> args{"--system", system(), "--layout", layout};
    args.insert(args.end(), more.begin(), more.end());
    return std::make_unique<Process>("gridlane_coordinator", args, dir_ + "/coordinator.log");
  }

  std::string dir_;
  std::string prefix_;
  pushseg::Config cfg_;
};

// This test as the coordinator of one worker application with two ranks.
struct FakeCoordinator {
  explicit FakeCoordinator(const pushseg::Config& cfg)
      : ctx(cfg, 0, "coordinator"), ch(ctx, kCoordinatorControlBase, inbox) {
    ch.connect(1, pushseg::SegKey{cfg.app_id("worker"), 0, kWorkerControlSegment}, kPatience);
  }
  bool start_job(std::uint32_t steps) {
    cm::JobStart job;
    job.width = 16;
    job.height = 16;
    job.steps = steps;
    job.snapshotEvery = steps;
    return pump(ch, [&] { return ch.established(); }) && ch.send(job);
  }

  pushseg::Context ctx;
  CoordinatorInbox inbox;
  CoordinatorChannel ch;
};

// This test as a worker application with two ranks: by default the only one.
struct FakeWorker {
  explicit FakeWorker(const pushseg::Config& cfg, pushseg::NodeId node = 1)
      : ctx(cfg, node, "worker"), ch(ctx, kWorkerControlSegment, inbox) {}
  // `process`: index in the layout.
  void connect(pushseg::SegNo process = 0) {
    const auto segment = static_cast<pushseg::SegNo>(kCoordinatorControlBase + process);
    ch.connect(0, pushseg::SegKey{kCoordinatorApp, 0, segment}, kPatience);
  }
  bool send_reply() {
    wm::VersionReply r;
    r.protocol = inbox.query->protocol;
    r.workers = 2;
    r.nonce = inbox.query->nonce;
    return ch.send(r);
  }
  // Up to the job's arrival, or the Shutdown's in place of it.
  bool answer_query() {
    return pump(ch, [&] { return inbox.query.has_value(); }) && send_reply() &&
           pump(ch, [&] { return inbox.job || inbox.shutdown; });
  }
  // Whether the coordinator has read something from this worker.
  bool was_read() {
    const auto* head = ch.inbox().at<std::uint64_t>(pairring::layout::kTxHead);
    return __atomic_load_n(head, __ATOMIC_ACQUIRE) != 0;
  }
  bool send_results() {
    wm::ResultSummary s;
    s.rank = 0;
    const bool first = ch.send(s);
    s.rank = 1;
    return ch.send(s) && first;
  }

  static constexpr pushseg::AppId kCoordinatorApp = 1;  // see SetUp()
  pushseg::Context ctx;
  WorkerInbox inbox;
  WorkerChannel ch;
};

// ---------------------------------------------------------------------------
// The coordinator leaves
// ---------------------------------------------------------------------------

TEST_P(ShutdownTest, WorkerEndsWhenCoordinatorLeavesBeforeTheChannelIsUp) {
  std::unique_ptr<Process> w;
  {
    pushseg::Context ctx(cfg_, 0, "coordinator");
    auto inbox = ctx.create_segment(kCoordinatorControlBase, pairring::region_size(kControlRing));
    inbox.publish();
    w = worker("1:0:2", 1);
    // The first doorbell is the worker's half of the handshake; it gets no answer.
    pushseg::Event ev;
    do {
      ASSERT_EQ(inbox.wait_event(ev, kPatience), pushseg::Status::kOk);
    } while (ev.type != pushseg::EventType::kNotify);
  }
  EXPECT_EQ(w->wait_exit(), 1) << w->log();
}

TEST_P(ShutdownTest, WorkerEndsWhenCoordinatorLeavesDuringTheRun) {
  const auto w = worker("1:0:2", 1);
  {
    FakeCoordinator c(cfg_);
    ASSERT_TRUE(c.start_job(kEndless));
    ASSERT_TRUE(pump(c.ch, [&] { return c.inbox.phases > 0; })) << w->log();
  }
  EXPECT_EQ(w->wait_exit(), 1) << w->log();
}

// The results are with the coordinator, only the Shutdown is missing.
TEST_P(ShutdownTest, WorkerSucceedsWhenCoordinatorLeavesAfterTheResults) {
  const auto w = worker("1:0:2", 1);
  {
    FakeCoordinator c(cfg_);
    ASSERT_TRUE(c.start_job(10));
    ASSERT_TRUE(pump(c.ch, [&] { return c.inbox.results == 2; })) << w->log();
    ASSERT_TRUE(w->wait_log("results sent")) << w->log();
  }
  EXPECT_EQ(w->wait_exit(), 0) << w->log();
}

TEST_P(ShutdownTest, WorkersEndWhenCoordinatorIsKilled) {
  const std::string layout = "0:0:2,1:0:2";
  const auto w0 = worker(layout, 0);
  const auto w1 = worker(layout, 1);
  const auto c = coordinator(layout,
                             {"--sim",
                              "3",
                              "--analysis",
                              "1",
                              "--steps",
                              std::to_string(kEndless),
                              "--every",
                              std::to_string(kEndless)});
  ASSERT_TRUE(w0->wait_log("starting the workers")) << w0->log();
  ASSERT_TRUE(w1->wait_log("starting the workers")) << w1->log();
  c->kill();
  EXPECT_EQ(w0->wait_exit(), 1) << w0->log();
  EXPECT_EQ(w1->wait_exit(), 1) << w1->log();
}

// ---------------------------------------------------------------------------
// A worker leaves
// ---------------------------------------------------------------------------

TEST_P(ShutdownTest, EveryoneEndsWhenAWorkerIsKilled) {
  const std::string layout = "0:0:2,1:0:2";
  const auto w0 = worker(layout, 0);
  const auto w1 = worker(layout, 1);
  const auto c = coordinator(layout,
                             {"--sim",
                              "3",
                              "--analysis",
                              "1",
                              "--steps",
                              std::to_string(kEndless),
                              "--every",
                              std::to_string(kEndless)});
  ASSERT_TRUE(w0->wait_log("starting the workers")) << w0->log();
  ASSERT_TRUE(w1->wait_log("starting the workers")) << w1->log();
  w1->kill();
  EXPECT_EQ(w0->wait_exit(), 1) << w0->log();
  EXPECT_EQ(c->wait_exit(), 1) << c->log();
}

// A coordinator that exits right after sending the Shutdown can break the
// channel of a worker that is still sending.
TEST_P(ShutdownTest, CoordinatorWaitsUntilTheWorkerHasLeft) {
  auto w = std::make_unique<FakeWorker>(cfg_);
  const auto c = coordinator("1:0:2", {});
  w->connect();
  ASSERT_TRUE(w->answer_query()) << c->log();
  ASSERT_TRUE(w->inbox.job);
  ASSERT_TRUE(w->send_results());
  ASSERT_TRUE(pump(w->ch, [&] { return w->inbox.shutdown.has_value(); })) << c->log();
  EXPECT_EQ(w->inbox.shutdown->reason, wm::ShutdownReason::done);
  std::this_thread::sleep_for(500ms);
  EXPECT_FALSE(c->exit_code()) << c->log();
  w.reset();
  EXPECT_EQ(c->wait_exit(), 0) << c->log();
}

TEST_P(ShutdownTest, CoordinatorDoesNotWaitForeverForAWorker) {
  FakeWorker w(cfg_);
  const auto c = coordinator("1:0:2", {"--timeout-ms", "3000"});
  w.connect();
  ASSERT_TRUE(w.answer_query()) << c->log();
  ASSERT_TRUE(w.inbox.job);
  ASSERT_TRUE(w.send_results());
  EXPECT_EQ(c->wait_exit(), 0) << c->log();  // `w` stays until the end of the test
}

TEST_P(ShutdownTest, WorkerIsToldWhenTheJobIsRejected) {
  auto w = std::make_unique<FakeWorker>(cfg_);
  const auto c = coordinator("1:0:2", {"--width", "2"});  // the model's minimum is 8
  w->connect();
  ASSERT_TRUE(w->answer_query()) << c->log();
  ASSERT_TRUE(w->inbox.shutdown);
  EXPECT_EQ(w->inbox.shutdown->reason, wm::ShutdownReason::abort);
  w.reset();
  EXPECT_EQ(c->wait_exit(), 2) << c->log();
}

// Not a rejected job: that is exit code 2. The coordinator sends the job once
// every worker has replied, so the second one leaves before the first replies.
TEST_P(ShutdownTest, WorkerLostBeforeItsJobIsNotARejectedJob) {
  auto w0 = std::make_unique<FakeWorker>(cfg_, 0);
  auto w1 = std::make_unique<FakeWorker>(cfg_, 1);
  const auto c = coordinator("0:0:2,1:0:2", {"--sim", "3", "--analysis", "1"});
  w0->connect(0);
  w1->connect(1);
  ASSERT_TRUE(pump(w1->ch, [&] {
    (void)w0->ch.poll();  // the queries go out once both channels are up
    return w1->inbox.query.has_value();
  })) << c->log();
  ASSERT_TRUE(w1->send_reply());
  ASSERT_TRUE(eventually([&] { return w1->was_read(); })) << c->log();
  w1.reset();
  ASSERT_TRUE(w0->answer_query()) << c->log();
  ASSERT_TRUE(pump(w0->ch, [&] { return w0->inbox.shutdown.has_value(); })) << c->log();
  EXPECT_EQ(w0->inbox.shutdown->reason, wm::ShutdownReason::abort);
  w0.reset();
  EXPECT_EQ(c->wait_exit(), 1) << c->log();
  EXPECT_NE(c->log().find("worker 1 lost"), std::string::npos) << c->log();
}

INSTANTIATE_TEST_SUITE_P(Backends,
                         ShutdownTest,
                         ::testing::Values("tcp", "shm"),
                         [](const ::testing::TestParamInfo<std::string>& i) { return i.param; });

}  // namespace
}  // namespace gridlane::grayscott
