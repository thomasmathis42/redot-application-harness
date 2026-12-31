# Redot Application Harness (RAH)

An **application harness** gives a large language model (LLM) access to functions and variables that software normally keeps behind its user interface. These obscured variables can lead to issues when the software is being used agentically because it's harder for the LLM to see what can go wrong. What is suitable for human use leads to ambiguity and deviation with agent use. This limitation applies even with computer use technology, such as Skydive, and can even persist with CLIs. Removing obfuscation improves outcome predictability and testing speed.

RAH exposes Redot editor operations and live game state through the Model Context Protocol (MCP). An agent can inspect the current state, predict what a change should do, then run the game and compare the result with that prediction. When something goes wrong, the agent can use the measured values to narrow down the cause and test a fix. Compared to normal Redot alone, RAH + Redot is faster and more efficient for troubleshooting development issues.

RAH is a great add-on for any game developer looking to embrace agentic development. As far as I'm aware, the Redot Engine is the first engine to have its own application harness of this kind. This sets up Redot as the engine of choice for anyone looking to embrace AI game dev, an approach expected to explode in 2027 and beyond.

## Why use RAH over stock Redot?

Stock Redot already runs headlessly. However, RAH lets an agent send inputs and read game variables at specific times without writing a custom test script. RAH makes an agent faster at diagnosing all error types, and allows it to catch certain kinds of errors it might miss using only stock Redot.

For example, a character can play its walk animation while stuck against a wall. An agent can press the right arrow and check whether `Player:position:x` increases. If the animation plays but the position stays fixed, the agent knows to investigate movement and collisions. It can edit a project copy, replay the same inputs and revert supported edits. This kind of game movement check is not possible with stock headless Redot without writing custom test code.

RAH is only used during development in conjunction with your agent. It is not a plugin that ships with your game. Your game remains fully compatible with vanilla Redot, allowing you to edit it by hand as desired.

### Benchmark

Agents used custom GDScript test drivers with stock Redot and the built-in
checker with RAH. Times are medians from ticket opening across six faulty
Night Line trials per method.

| Method | All eight causes logged | Report finished |
| --- | ---: | ---: |
| Stock Redot 26.3 | 42.94 s | 63.18 s |
| RAH | 23.88 s | 48.99 s |

Both methods found all eight causes and passed both clean controls.
RAH cut diagnosis time by 44% and report time by 22% in this game.
See [methods and limits](docs/RELEASE.md#night-line-diagnosis-benchmark).

## Try it

**Windows x86-64 · Redot 26.3 stable · [Unsigned alpha](docs/RELEASE.md)**

Use trusted projects only. Scripts and native extensions run with your permissions.
Back up your project before applying changes through the experimental [bridge](docs/BRIDGE.md).

Extract the Windows ZIP or [build from source](docs/BUILDING.md).
In PowerShell, open the extracted `rah` folder and run `.\rah.exe version`.
Expect `rah 0.1.0-alpha.1 (Redot 26.3)`.

### Edit, check and revert

Add this stdio server to your [MCP client](docs/CLIENTS.md).
Replace `<bundle>` with the full path to the extracted `rah` folder.

```json
{
  "mcpServers": {
    "rah": {
      "command": "<bundle>/rah.exe",
      "args": [
        "serve",
        "--project", "<bundle>/example",
        "--redot", "<bundle>/redot.windows.editor.x86_64.exe",
        "--session", "example"
      ]
    }
  }
}
```

Ask your agent to run this check.

> Call `host_info`. In `res://main.tscn`, set the Label text to `Ready` with
> `node_set_property`. Save and keep the transaction ID. Run `game_run`
> for one second with `"probes":[{"path":"Label:text","at":[0.5]}]`.
> Verify a clean run and a sample of `Ready`. Call `transaction_revert`
> with the saved ID. Repeat the run and verify `RAH fixture`.

### Check without an MCP client

With Python 3.10+, save this as `rules.json` in the extracted folder.

```json
[{"duration": 1, "expect": [{"at": 0.5, "path": "Label:text", "op": "eq", "value": "Ready"}]}]
```

```powershell
New-Item -ItemType Directory scratch
python -B tools/rah_check.py --verify --plans rules.json --project example --work-root scratch
```

Expect exit code 1. The original example still says `RAH fixture` at 0.5 seconds.
The agent edited its own copy.

## How it works

We layer harnesses onto LLMs so we can understand and interface with them in a way we understand. An application harness is layered onto software aimed at human use so that the LLM can better understand it. Application harnesses thus fill a critical gap in the existing agentic architecture. They bridge the gap between software engineered for humans and software engineered for agents. They add an additional layer of translation that has, until now, only been roughly approximated by MCP and computer use approaches. Using MCP between the agent and the application harness makes the new layer backward compatible and easy to adopt.

![The agent contains an LLM and a harness. The agent communicates with the software through an application harness. All connections are bidirectional.](docs/rah-agent-diagram.png)

Application harnesses do not replace the software a user works with. RAH does not replace the Redot Engine. This is an additional layer that is run concurrently with the original. All products and results the agent makes can be reviewed and edited in the original software by a human. Preserving a human in the loop is how this differs from earlier attempts at this concept that sought to delete the original software entirely from the equation.

```mermaid
flowchart LR
    client[MCP client] <-->|stdio| launcher[RAH launcher]
    launcher <--> editor[Redot editor<br/>on a workspace copy]
    editor <-->|inputs and samples| game[Headless game run]
    project[Your project] -->|copied| editor
    editor -.->|optional handoff| bridge[Bridge add-on<br/>in your editor]
    bridge -.-> project
    project -->|temporary copy| checker[Standalone checker]
```

Each session has separate files and user data. The checker tests specified
inputs, times and properties. Confirm suspected causes in code and judge
visuals and feel in play.

RAH can be used with any model able to use MCP and agentic workflows. This includes all frontier models and many local options.

## Documentation

[Setup and exports](LOCAL.md) · [Client configuration](docs/CLIENTS.md) ·
[Bridge](docs/BRIDGE.md) · [Building and testing](docs/BUILDING.md) ·
[Release notes](docs/RELEASE.md) · [Contributing](CONTRIBUTING.md)

## License

[MIT](LICENSE). Patches include Redot and Godot code.
See the [engine license](licenses/redot/LICENSE.txt) and
[third-party notices](licenses/redot/COPYRIGHT.txt).
The Windows ZIP includes notices in `licenses`.
