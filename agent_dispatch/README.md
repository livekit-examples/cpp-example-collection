# Agent dispatch

`AgentDispatcher` is a stand-in robot. It dispatches an agent on demand, in place of a wake word. It is the C++ version of the Python `dispatcher.py` in the Teleop agents.

The program does these steps:

1. It joins the room of its token and sets the robot attributes (`lk.portal.role=robot`).
2. It answers the `get_robot_config` RPC with a minimal discovery document.
3. It publishes the microphone with echo cancellation, and it plays the agent's voice.
4. It publishes three simulated data tracks with JSON schemas: `/battery_state`, `/speed_mph`, and `/angular_velocity_deg_s`.

Keys:

| Key | Action |
|-----|--------|
| `d` | Create a dispatch of the agent into this room |
| `q` | Delete the dispatch. The agent leaves. |
| Ctrl+C | Exit. The program deletes an open dispatch first. |

Use headphones. The echo canceller helps, but speaker audio can still reach the microphone.

## Requirements

- The agent must run in the same LiveKit project, and it must register with an agent name (default `hey-ros`).
- The C++ SDK must include `livekit/api/agent_dispatch_client.h`.

## Run

The C++ SDK cannot create access tokens. Create a join token with the `lk` CLI. The token needs `canUpdateOwnMetadata`, because the program sets its own attributes.

```bash
export LIVEKIT_URL=wss://your-project.livekit.cloud
export LIVEKIT_API_KEY=<api-key>
export LIVEKIT_API_SECRET=<api-secret>
export LIVEKIT_TOKEN=$(lk token create --api-key "$LIVEKIT_API_KEY" --api-secret "$LIVEKIT_API_SECRET" \
  --join --room dispatch-test --identity robot-demo --grant '{"canUpdateOwnMetadata":true}' \
  --valid-for 24h | awk '/Access token:/ {print $3}')

./build/agent_dispatch/AgentDispatcher --agent-name hey-ros
```

The API key and secret sign the dispatch requests. The dispatch goes to the room of the token.

Options:

| Option | Environment | Default |
|--------|-------------|---------|
| `--url` | `LIVEKIT_URL` | none |
| `--token` | `LIVEKIT_TOKEN` | none |
| `--agent-name` | `HEY_ROS_AGENT_NAME` | `hey-ros` |
| `--battery` | | `0.73` (starting battery fraction) |
| `--rate` | | `10` (data frames per second) |

If no agent joins within 15 seconds of a dispatch, the program prints a warning. Make sure that the agent runs in the project of `LIVEKIT_URL`.
