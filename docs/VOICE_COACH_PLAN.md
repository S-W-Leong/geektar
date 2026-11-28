# Geektar voice coach implementation plan

Use the existing kube32 synth for sound and played-note history. Run an Agora voice session against a small authenticated MCP server that exposes the two coach actions described in [the strategy brief](../hackathon-strategy.md).

1. **Score and selection.** Add a local score loader for the team's arrangement of *Perfect*. Support a section, an inclusive note or bar range, a playback speed and repeats. Verify that selecting a single note and slowing or repeating a phrase preserves pitch and relative onset timing. Start with the chord cue already documented in the repo. Load the team's melody when its note data is available.
2. **Agora setup.** Inspect an official Agora quickstart and use the installed Agora documentation resources to verify the Agent Studio or quickstart connection. Prepare the smallest repeatable launch path using the project's existing Agora credentials if available.
3. **Voice behavior.** Write the paste-ready coach instructions and a judge walkthrough. Make sure the voice agent demonstrates the requested material, remembers its selection on retry and grounds feedback in newly observed playing.
4. **MCP and synth connection.** Expose `start_practice` and `review_take` over Streamable HTTP. Send playback to the existing synth's `/play` route, and snapshot the synth history cursor for each practice take so review reads fresh player events from `/history`. Validate input before playback and report synthesis or capture failures.
5. **Verification.** Use an actual MCP client against a local server and simulate the synth when the devices are unavailable. Verify tool discovery, note playback, exclusion of coach events from feedback and the empty take. Check the live voice path independently when Agora project access and a reachable endpoint are available.

The score, Agora setup and prompt were assigned separate files. The MCP adapter integrates the score with Andrew's synth API. The [setup guide](AGORA_SETUP.md) provides the launch path and the [coach prompt](GEEKTAR_COACH_PROMPT.md) provides the voice walkthrough.

## Verification

- The official Agora quickstart started locally. Its config endpoint requires valid Agora project credentials before an RTC call can start.
- The local MCP smoke test used the official SDK client and a simulated synth. It exercised bearer authentication, tool discovery, score selection, playback, a missed chord, a corrected retry, and a take with no strums.
- The team score still needs the prepared chorus melody. The bundled chorus cue is playable by bar, and the original warmup exercises note selection.
