# Music service contract v1

An enabled plugin may declare `musicService` in `plugin.json`. Firmware discovers
services from manifests; it does not identify Music Assistant or other external
services by name, host, protocol, or player ID. A plugin without this field keeps
its existing tools/actions and does not become a selectable music service.

```json
{
  "musicService": {
    "version": 1,
    "aliases": ["Example Music"],
    "statusTool": "plugin_example_status",
    "actions": {
      "play_my_wave": "plugin_example_default",
      "play_query": "plugin_example_search_play",
      "play": "plugin_example_resume",
      "pause": "plugin_example_pause",
      "next": "plugin_example_next",
      "prev": "plugin_example_previous"
    }
  }
}
```

Bindings must reference tools defined in the same manifest. Duplicate bindings,
unsupported action names, and unsupported contract versions are rejected. The
status tool cannot also be a modifying action. The service ID is `plugin:<id>`;
the display name comes from the manifest. Exact IDs take precedence over aliases;
ambiguous human-readable names require clarification. `yandex` and `spotify` are
built-in adapters, retaining their existing web players and HTTP endpoints.

The optional `musicService.shuffleTool` references one additional, unique tool.
Older v1 firmware ignores this field and can still use the plugin's own tool.
New firmware routes shuffle to the active player. Explicit on/off commands set
`enabled`. Only a deliberate toggle sends `toggle: true`, which requires a known
prior state. A successful response must confirm the new flag on the same queue.

## Status and action results

`statusTool` receives `{}` and must have no playback side effects. Return compact
JSON (the existing runner's `json` wrapper is handled by the dispatcher):

```json
{"ok":true,"available":true,"state":"playing","playerId":"configured-player",
 "itemId":"queue-item-123","title":"Track title","positionMs":42000}
```

`state` must be `playing`, `paused`, or `idle`. `itemId` identifies a queue item,
not merely a title: next-track verification requires a changed identity. Report
only the configured target player's activity, not arbitrary players elsewhere.
An unconfigured service should return `ok:true, available:false, state:idle`.
A configured but unreachable server must return `ok:false` with an error; never
invent `idle` on a network failure. Keep status fast and bounded (MA uses a
5-second runner budget). Status for different services is requested in parallel.

Actions receive the common arguments: `action`, optional `query`, `seconds`,
`mode` (`absolute`/`relative`), and `service`. Ignore dispatcher fields that your
tool does not need. The supported action names are `play_my_wave` (your configured
default source), `play_query`, `play_liked`, `play` (resume), `play_pause`, `pause`,
`stop`, `next`, `prev`, `seek`, `like`, `dislike`, `open`. Declare only implemented
actions. Do not substitute a different operation for an unsupported action.

Return `ok:false, error:...` on failure. `ok:true, accepted:true` means accepted,
not verified. A plugin may return `confirmed:true` only after checking the intended
effect (for example, a changed queue-item ID and playing state after next).
This avoids another runner startup. Otherwise the dispatcher polls status for
playback actions; an unknown outcome is reported without automatically repeating
the mutation. Non-playback actions such as like/seek/open should confirm their
own effect. Runner timeouts and the assistant's overall tool deadline still apply.

Successful confirmed transport actions return `silent:true, stopSession:true`. Both voice
backends end the turn without a spoken follow-up. A confirmed `like` is an exception:
`silent:false, confirmationText:"Лайк поставлен", stopSession:true` requests that short
spoken acknowledgement. Errors are not silenced.
Instructions also prohibit a spoken preamble; a model that speaks before calling
the tool cannot have that already-played audio undone by a later result.

## Routing and UI

1. Explicit `service` wins; missing/unavailable/ambiguous services are errors.
2. New launches (`play_my_wave`, `play_query`, `play_liked`, `open`) use the saved
   selection when the caller omits `service`.
3. Transport uses the sole playing service; if none plays, the sole paused service.
   Multiple candidates or unknown status require clarification. It never silently
   falls back to the default selection.
4. Selection does not start/stop playback. Errors do not change selection. A
   disabled/uninstalled selected plugin remains unavailable until another is selected.
5. Special plugin tools remain available. Tools mapped in `musicService.actions`
   are intercepted in the voice tool path and routed with that service explicitly.
   Additional tools (playlists, queue, sleep timer, etc.) keep their own behavior.

Existing local quick music commands use the same dispatcher. Explicit video
commands keep Android media keys. Generic keys retain video fallback only when
there is no active music player, never after a music-service error.

`GET /api/music/provider` returns `{ok, provider, services:[{id,name,actions}]}`.
`POST /api/music/provider` accepts `{provider}` and persists it in
`music-selection.json`, initialized once from the legacy Yandex/Spotify choice.
`GET /api/music/services` includes normalized status. `POST /api/music/control`
accepts the common arguments; its optional `timingMs` reports route/execute/verify.
The switch uses the registry; plugin buttons expose declared actions. The Yandex
interface and Spotify iframe remain in place. Browser mutations must be same-origin.

## Compatibility and boundaries

Install a contract-aware daemon to enable automatic discovery/routing. The MA
package itself still uses the existing plugin runner and configurable server URL,
secret token, target player and source URIs. No account or LAN address is bundled.
An old firmware may ignore the contract and expose the plugin's dedicated tools.

This contract does not implement synchronized multiroom playback, automatically
stop music on other rooms/devices, or create subscriptions for every service.
Unknown/ambiguous playback is resolved conservatively rather than guessed.
