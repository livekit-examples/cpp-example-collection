/*
 * Copyright 2026 LiveKit, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/// A stand-in robot that dispatches an agent on demand, like a wake word would.
///
/// Usage:
///   AgentDispatcher [--url URL] [--token TOKEN] [--agent-name NAME] [--battery 0.73] [--rate 10]
///
/// Environment fallbacks: LIVEKIT_URL, LIVEKIT_TOKEN, HEY_ROS_AGENT_NAME.
/// LIVEKIT_API_KEY and LIVEKIT_API_SECRET sign the dispatch requests.
///
/// Joins the room of the token, publishes the microphone and three simulated
/// data tracks, and plays the agent's voice. Keys: d dispatches the agent, q
/// deletes the dispatch (the agent leaves), Ctrl+C exits. Use headphones: the
/// echo canceller helps, but speaker audio can still reach the microphone.

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "livekit/api/agent_dispatch_client.h"
#include "livekit/livekit.h"

#ifdef _WIN32
#include <conio.h>
#else
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

using namespace livekit;
using json = nlohmann::json;

namespace {

constexpr auto kAgentJoinTimeout = std::chrono::seconds(15);

const json kBatterySchema = {
    {"type", "object"},
    {"required", {"percentage", "voltage"}},
    {"properties",
     {{"percentage", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
      {"voltage", {{"type", "number"}}},
      {"power_supply_status", {{"type", "integer"}}}}},
};
const json kNumberSchema = {
    {"type", "object"}, {"required", {"data"}}, {"properties", {{"data", {{"type", "number"}}}}}};
// The smallest discovery document the Teleop workspace accepts: a robot with nothing to control.
const json kDiscovery = {
    {"schema_version", 1},
    {"control", {{"scope", "robot"}, {"ownership", "portal_active_operator"}}},
    {"control_interfaces", json::object()},
};

std::atomic<bool> g_running{true};
std::atomic<char> g_key{0};

void handleSignal(int) { g_running.store(false); }

std::string getenvOr(const char* name, std::string fallback) {
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0' ? std::string(value) : std::move(fallback);
}

struct Args {
  std::string url = getenvOr("LIVEKIT_URL", "");
  std::string token = getenvOr("LIVEKIT_TOKEN", "");
  std::string agent_name = getenvOr("HEY_ROS_AGENT_NAME", "hey-ros");
  double battery = 0.73; // starting battery fraction, 0 to 1
  double rate = 10.0;    // data frames per second
};

std::optional<Args> parseArgs(int argc, char* argv[]) {
  Args args;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string flag = argv[i];
    const std::string value = argv[i + 1];
    if (flag == "--url") {
      args.url = value;
    } else if (flag == "--token") {
      args.token = value;
    } else if (flag == "--agent-name") {
      args.agent_name = value;
    } else if (flag == "--battery") {
      args.battery = std::stod(value);
    } else if (flag == "--rate") {
      args.rate = std::stod(value);
    } else {
      return std::nullopt;
    }
  }
  if (argc % 2 == 0 || args.url.empty() || args.token.empty() || args.rate <= 0) {
    return std::nullopt;
  }
  return args;
}

struct Telemetry {
  json battery;
  double mph;
  double deg_s;
};

double round2(double v) { return std::round(v * 100) / 100; }

/// Battery frame, speed in mph and yaw rate in deg/s, all smooth functions of time.
Telemetry telemetry(double elapsed, double battery_start) {
  const double fraction = std::max(0.0, battery_start - elapsed / 36000); // about 1 percent per 6 minutes
  return {{{"percentage", std::round(fraction * 10000) / 10000},
           {"voltage", round2(21.0 + 4.2 * fraction)},
           {"power_supply_status", 2}},
          round2(3 + 2 * std::sin(elapsed / 5)),
          std::round(150 * std::sin(elapsed / 3)) / 10};
}

/// Restores the terminal mode on scope exit and reads single key presses without Enter.
class KeyReader {
public:
  KeyReader() {
#ifndef _WIN32
    if (tcgetattr(STDIN_FILENO, &saved_) == 0) {
      termios raw = saved_;
      raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO); // ISIG stays on, so Ctrl+C still works
      tcsetattr(STDIN_FILENO, TCSANOW, &raw);
      restore_ = true;
    }
#endif
    thread_ = std::thread([] {
      while (g_running.load()) {
#ifdef _WIN32
        if (_kbhit()) {
          g_key.store(static_cast<char>(_getch()));
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
#else
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        char c = 0;
        if (poll(&fd, 1, 100) > 0 && read(STDIN_FILENO, &c, 1) == 1) {
          g_key.store(c);
        }
#endif
      }
    });
  }
  ~KeyReader() {
    g_running.store(false);
    thread_.join();
#ifndef _WIN32
    if (restore_) {
      tcsetattr(STDIN_FILENO, TCSADRAIN, &saved_);
    }
#endif
  }
  KeyReader(const KeyReader&) = delete;
  KeyReader& operator=(const KeyReader&) = delete;

private:
  std::thread thread_;
#ifndef _WIN32
  termios saved_{};
  bool restore_ = false;
#endif
};

class DispatcherDelegate final : public RoomDelegate {
public:
  void onParticipantConnected(Room&, const ParticipantConnectedEvent& event) override {
    if (event.participant && event.participant->kind() == ParticipantKind::Agent) {
      std::cout << "\r[room] agent joined: " << event.participant->identity() << std::endl;
    }
  }
  void onParticipantDisconnected(Room&, const ParticipantDisconnectedEvent& event) override {
    if (event.participant && event.participant->kind() == ParticipantKind::Agent) {
      std::cout << "\r[room] agent left: " << event.participant->identity() << std::endl;
    }
  }
  void onDisconnected(Room&, const DisconnectedEvent& event) override {
    // The agent deletes its room on close when delete_room_on_close is on. That ends this test.
    std::cout << "\r[room] disconnected, reason " << static_cast<int>(event.reason) << std::endl;
    g_running.store(false);
  }
};

bool agentInRoom(const Room& room) {
  for (const auto& weak : room.remoteParticipants()) {
    if (auto p = weak.lock(); p && p->kind() == ParticipantKind::Agent) {
      return true;
    }
  }
  return false;
}

/// Publishes a data track that declares a JSON schema and JSON frame encoding.
std::shared_ptr<LocalDataTrack> publishJson(LocalParticipant& me, const std::string& name, const std::string& msg_type,
                                            const json& definition) {
  DataTrackSchemaId schema{msg_type, DataTrackSchemaEncoding::JsonSchema};
  if (!me.defineSchema(schema, definition.dump())) {
    std::cerr << "[warn] could not define schema " << msg_type << "; publishing " << name << " anyway\n";
  }
  DataTrackPublishOptions options;
  options.name = name;
  options.schema = schema;
  options.frame_encoding = DataTrackFrameEncoding::Json;
  auto track = me.publishDataTrack(options);
  if (!track) {
    throw std::runtime_error("publish " + name + " failed: " + track.error().message);
  }
  return track.value();
}

void push(const std::shared_ptr<LocalDataTrack>& track, const json& frame) {
  const std::string text = frame.dump();
  (void)track->tryPush(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

void printApiError(const api::AgentDispatchError& error) {
  std::cout << "\r[api] " << (error.code.empty() ? "error" : error.code) << ": " << error.message << std::endl;
}

void printUsage() {
  std::cerr << "Usage: AgentDispatcher [--url URL] [--token TOKEN] [--agent-name NAME] [--battery F] [--rate HZ]\n"
               "  or set LIVEKIT_URL and LIVEKIT_TOKEN. LIVEKIT_API_KEY and LIVEKIT_API_SECRET\n"
               "  sign the dispatch requests. The token needs canUpdateOwnMetadata.\n";
}

} // namespace

int main(int argc, char* argv[]) {
  {
    const auto t0 = telemetry(0, 0.73);
    assert(t0.battery["percentage"] == 0.73 && t0.mph == 3 && t0.deg_s == 0 && "telemetry self-check");
    (void)t0;
  }

  const auto args = parseArgs(argc, argv);
  if (!args) {
    printUsage();
    return 1;
  }
  auto dispatcher = api::AgentDispatchClient::fromEnv(args->url);
  if (!dispatcher) {
    std::cerr << "[error] " << dispatcher.error().message << "\n";
    return 1;
  }
  const api::AgentDispatchClient& client = dispatcher.value();

  std::signal(SIGINT, handleSignal);
#ifdef SIGTERM
  std::signal(SIGTERM, handleSignal);
#endif

  livekit::initialize(LogLevel::Warn);
  int exit_code = 0;
  try {
    PlatformAudio platform_audio; // plays subscribed agent audio and feeds the echo canceller
    DispatcherDelegate delegate;
    auto room = std::make_unique<Room>();
    room->setDelegate(&delegate);

    RoomOptions options;
    options.auto_subscribe = true;
    if (!room->connect(args->url, args->token, options)) {
      throw std::runtime_error("failed to connect to " + args->url);
    }
    const std::string room_name = room->roomInfo().name;
    auto me = room->localParticipant().lock();
    if (!me) {
      throw std::runtime_error("unable to lock local participant");
    }
    const std::string identity = me->identity();

    // The agent's RobotRoom lists only participants with this role, so the robot must set it.
    me->setAttributes({{"lk.portal.role", "robot"}, {"lk.portal.version", "3"}, {"lk.fleet.model", "mock"}});
    me->registerRpcMethod("get_robot_config",
                          [](const RpcInvocationData&) -> std::optional<std::string> { return kDiscovery.dump(); });

    PlatformAudioOptions mic_options; // echo cancellation, noise suppression, auto gain on
    auto mic = LocalAudioTrack::createLocalAudioTrack("microphone", platform_audio.createAudioSource(mic_options));
    TrackPublishOptions mic_publish;
    mic_publish.source = TrackSource::SOURCE_MICROPHONE;
    me->publishTrack(mic, mic_publish);

    auto battery = publishJson(*me, "/battery_state", "sensor_msgs/msg/BatteryState", kBatterySchema);
    auto speed = publishJson(*me, "/speed_mph", "std_msgs/msg/Float64", kNumberSchema);
    auto yaw = publishJson(*me, "/angular_velocity_deg_s", "std_msgs/msg/Float64", kNumberSchema);

    std::optional<std::string> dispatch_id;
    std::optional<std::chrono::steady_clock::time_point> dispatched_at;

    auto dispatchAgent = [&] {
      if (dispatch_id) {
        std::cout << "\r[key] the agent is already dispatched. Press q first." << std::endl;
        return;
      }
      // One room is both the voice room and the robot room, as on the real robot.
      api::CreateAgentDispatchRequest req;
      req.agent_name = args->agent_name;
      req.room = room_name;
      req.metadata = json{{"robot_room", room_name}, {"robot_identity", identity}, {"user_identity", identity}}.dump();
      auto result = client.createDispatch(req).get();
      if (!result) {
        printApiError(result.error());
        return;
      }
      dispatch_id = result.value().id;
      dispatched_at = std::chrono::steady_clock::now();
      std::cout << "\r[key] dispatched " << args->agent_name << ": " << *dispatch_id << std::endl;
    };

    auto undispatchAgent = [&] {
      if (!dispatch_id) {
        std::cout << "\r[key] no agent is dispatched. Press d first." << std::endl;
        return;
      }
      // The server terminates the dispatch's job and removes the agent participant.
      auto result = client.deleteDispatch(*dispatch_id, room_name).get();
      if (!result) {
        printApiError(result.error());
        return;
      }
      std::cout << "\r[key] deleted dispatch " << *dispatch_id << std::endl;
      dispatch_id.reset();
      dispatched_at.reset();
    };

    std::cout << identity << " is in room " << room_name << " at " << args->url << ".\n"
              << "d: dispatch, q: undispatch, Ctrl+C: exit" << std::endl;

    {
      KeyReader keys;
      const auto started = std::chrono::steady_clock::now();
      const auto period = std::chrono::duration<double>(1.0 / args->rate);
      while (g_running.load()) {
        switch (g_key.exchange(0)) {
          case 'd':
          case 'D':
            dispatchAgent();
            break;
          case 'q':
          case 'Q':
            undispatchAgent();
            break;
          default:
            break;
        }
        if (dispatched_at && std::chrono::steady_clock::now() - *dispatched_at > kAgentJoinTimeout) {
          if (!agentInRoom(*room)) {
            std::cout << "\r[warn] no agent joined after " << kAgentJoinTimeout.count() << " s. Is " << args->agent_name
                      << " running in " << args->url << "?" << std::endl;
          }
          dispatched_at.reset(); // warn once per dispatch
        }

        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        const auto t = telemetry(elapsed, args->battery);
        push(battery, t.battery);
        push(speed, {{"data", t.mph}});
        push(yaw, {{"data", t.deg_s}});
        std::this_thread::sleep_for(period);
      }
    }

    if (dispatch_id) { // never leave an agent running in the cloud after this program exits
      undispatchAgent();
    }
    me.reset();
    room->setDelegate(nullptr);
    room.reset();
  } catch (const std::exception& error) {
    std::cerr << "[error] " << error.what() << "\n";
    exit_code = 1;
  }
  livekit::shutdown();
  return exit_code;
}
