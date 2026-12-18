# kdenliveAI

> **Shared as-is.** This is published so the work stays available to anyone who
> finds it useful. It is not actively maintained: issues and pull requests may go
> unanswered, and it comes with no warranty (see the license).

A fork of [Kdenlive](https://kdenlive.org) that adds an MCP
([Model Context Protocol](https://modelcontextprotocol.io)) server inside the
application, so AI assistants can drive the editor.

The server runs in the Kdenlive process itself, on the GUI thread, against
the project you have open. There is no plugin, gateway or second process.
Edits go through Kdenlive's own project model and land on its undo stack
(project settings changes are the exception, as in the Project Settings
dialog), so the result is a normal `.kdenlive` project you can keep editing by
hand.

![The timeline after an MCP client built the edit](docs/screenshots/timeline.png)

The fork lives on the `mcp-26.04` branch, on top of Kdenlive 26.04. The
upstream Kdenlive README follows the fork section below, unchanged.

## What you can do

`tools/list` returns 83 tools, each with a JSON Schema. The list below is
taken from the command table in `src/ai/aicommands.cpp` plus the two
protocol-level tools, `capabilities` and `batch`. Positions and durations are
in frames, and most of them also take a `*_seconds` form.

| Purpose | Tools |
|---|---|
| Session and projects | `status`, `capabilities`, `project_new`, `project_open`, `project_save`, `project_info`, `project_settings_get`, `project_settings_set`, `profile_list` |
| Interchange | `otio_import`, `otio_export` (OpenTimelineIO) |
| Project bin | `bin_add`, `bin_list`, `bin_folder_add`, `bin_rename`, `bin_move`, `bin_delete`, `bin_clip_info`, `bin_clip_set`, `bin_proxy`, `bin_add_color` |
| Titles | `bin_add_title`, `title_get`, `title_update` |
| Tracks and audio mixer | `timeline_list`, `track_add`, `track_set`, `track_delete`, `track_volume`, `track_pan` |
| Timeline editing | `clip_insert`, `clip_move`, `clip_cut`, `clip_resize`, `clip_delete`, `clip_speed`, `clip_time_remap`, `clip_group`, `clip_ungroup`, `range_remove`, `multicam_select` |
| Effects | `effect_list`, `effect_add`, `clip_effects`, `effect_remove`, `effect_params`, `effect_set`, `effect_keyframes`, `effect_enable`, `effect_move`, `effect_analyse` |
| Audio on clips | `audio_fade`, `clip_volume` |
| Transitions and compositions | `composition_add`, `composition_list`, `composition_params`, `composition_set`, `composition_keyframes`, `composition_move`, `composition_resize`, `composition_delete` |
| Guides and markers | `guide_add`, `guide_list`, `guide_edit`, `guide_delete`, `clip_marker_add`, `clip_marker_list`, `clip_marker_edit`, `clip_marker_delete` |
| Subtitles | `subtitle_add`, `subtitle_list`, `subtitle_edit`, `subtitle_delete`, `subtitles_from_speech` (Whisper, using a model that is already installed) |
| Checking the work | `monitor_seek`, `frame_screenshot` (renders a frame through MLT, which also works on a hidden display) |
| Rendering | `render_presets`, `render_start`, `render_status` |
| Undo | `undo`, `redo`, `undo_history` |
| Many edits in one call | `batch` |

What each tool does, its rules and its limits are in
[docs/MCP.md](docs/MCP.md).

## Screenshots

![The timeline after an MCP client built the edit](docs/screenshots/timeline.png)

The timeline after an MCP client built an edit from generated test clips:
three video tracks, a title, a dissolve, vignette and sepia effects, music
with fades, guides and three subtitles.

![Two frames returned by frame_screenshot](docs/screenshots/frames.png)

Two frames of that edit returned by `frame_screenshot`: the title over the
first clip, and the middle of the dissolve.

## Build, install and run

Build it the way you build Kdenlive. Install the dependencies (Qt 6, KDE
Frameworks 6, MLT, KDDockWidgets) as described in [dev-docs/build.md](dev-docs/build.md),
then check out this branch and configure it with a prefix of its own, so it
does not replace a Kdenlive installed by your distribution:

```bash
git checkout mcp-26.04
cmake -B build -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_INSTALL_PREFIX=$HOME/.local/kdenliveAI
ninja -C build
ninja -C build install
. build/prefix.sh          # points XDG_DATA_DIRS etc. at the prefix
$HOME/.local/kdenliveAI/bin/kdenlive
```

Run the installed build, not the one in `build/`, and with the prefix's
environment (`build/prefix.sh`, see dev-docs/build.md). Kdenlive finds its
effect and transition data through `XDG_DATA_DIRS`; without it "dissolve",
"wipe" and the fade effects are missing.

## Enabling the MCP server

The server is on by default. It starts once the main window is up and listens
on `http://127.0.0.1:8395/mcp`.

- Config keys: `mcp_enabled` (default `true`) and `mcp_port` (default
  `8395`) in group `[ai]` of `kdenliverc`. There is no settings page for
  them yet. Edit the file, or run
  `kwriteconfig6 --file kdenliverc --group ai --key mcp_port 8400`, and
  restart Kdenlive.
- Launch flags, for one run: `--mcp-port=8400` serves on another port,
  `--no-mcp` turns the server off, and `--unattended` skips the startup
  questions (crash recovery, autosave, welcome screen) for a Kdenlive that
  nobody is watching.
- Health check: `curl http://127.0.0.1:8395/health` answers with the
  version, the endpoint and the tool count.

If the port is already taken, Kdenlive logs a warning and runs without the
server.

## Connecting a client

Any MCP client that speaks streamable HTTP can connect. A generic client
configuration:

```json
{
  "mcpServers": {
    "kdenlive": {
      "type": "http",
      "url": "http://127.0.0.1:8395/mcp"
    }
  }
}
```

The same check with plain JSON-RPC:

```bash
curl -s http://127.0.0.1:8395/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
```

The tools act on the running editor, so the client reports the server as
unreachable while Kdenlive is closed.

## Security

The server binds to the loopback interface only, so it can't be reached from
the network. A request with an `Origin` header naming another host gets
403, which blocks DNS-rebinding attacks from web pages. There is no
authentication: any program running as your user on this computer can drive
the editor, just as it could through the GUI. Use it on a machine you
control. Don't forward the port.

## Tests

`tests/mcp/run_headless.sh WORKDIR` runs the end-to-end suite
(`tests/mcp/e2e.py`, or `SUITE=features` for `tests/mcp/features.py`)
against the installed build. It uses a private D-Bus session, a virtual X
display and private config directories, so no window reaches your desktop.
The test media are generated by `tests/mcp/make_media.sh` from FFmpeg test
sources. WORKDIR is deleted and recreated, so give it a scratch path. The
script refuses to start while anything already answers on port 8395.

## Authors

The AI-control work in this fork is by James Belcher ([fixstuff](https://github.com/fixstuff)), with Claude (Anthropic).

## License

Same as Kdenlive: GPL, under the license files kept from upstream
([COPYING](COPYING) and [LICENSES/](LICENSES/)). The MCP code in `src/ai/` is
`GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL`, as its SPDX headers say.

This project is not affiliated with or endorsed by KDE e.V. or the Kdenlive
project.

---

*The upstream Kdenlive README, unchanged:*

![](data/pics/kdenlive-logo.png)

# Kdenlive

Kdenlive is a powerful, free and open-source video editor that brings professional-grade video editing capabilities to everyone. Whether you're creating a simple family video or working on a complex project, Kdenlive provides the tools you need to bring your vision to life.

For more information about Kdenlive's features, tutorials, and community, please visit our [official website](https://kdenlive.org).

There you can also find downloads for both stable releases and experimental daily builds for Kdenlive.

## Contributing to Kdenlive

Kdenlive is a community-driven project, and we welcome contributions from everyone! There are many ways to contribute beyond coding:

- Help translate Kdenlive into your language
- Report and triage bugs
- Write documentation
- Create tutorials
- Help other users on forums and bug trackers

Visit [kdenlive.org](https://kdenlive.org) to learn more about non-code contributions.

## Developer Information

### Technology Stack

Kdenlive is written in C++ and is using these technologies and frameworks:

- **Core Framework**: MLT for video editing functionality
- **GUI Framework**: Qt and KDE Frameworks 6
- **Additional Libraries**: frei0r (video effects), LADSPA (audio effects)

### Getting Started

1. Check out our [build instructions](dev-docs/build.md) to set up your development environment
2. Familiarize yourself with the [architecture](dev-docs/architecture.md) and [coding guidelines](dev-docs/coding.md)
4. If the MLT library is new to you check out [MLT Introduction](dev-docs/mlt-intro.md)
3. Join our Matrix channel `#kdenlive-dev:kde.org` for developer discussions and support

### Contributing Code

Kdenlive's primary development happens on [KDE Invent](https://invent.kde.org/multimedia/kdenlive). While we maintain a GitHub mirror, all code contributions should be submitted through KDE's GitLab instance. For more information about KDE's development infrastructure, visit the [KDE GitLab documentation](https://community.kde.org/Infrastructure/GitLab).

### Finding Things to Work On

- Browse open issues on [KDE Invent](https://invent.kde.org/multimedia/kdenlive/-/issues), for example those labeled with [First Task](https://invent.kde.org/multimedia/kdenlive/-/issues?label_name%5B%5D=First%20Task)
- Check the [KDE Bug Tracker](https://bugs.kde.org) for reported issues
- Look for issues tagged with "good first issue" or "help wanted"

Need help getting started? Join our Matrix channel `#kdenlive-dev:kde.org` - our community is friendly and always ready to help new contributors!

Please get in touch with us before working on a task, either by commenting in the issue or through our Matrix channel.
