# Physical AI Hackathon Malaysia | Team strategy brief

**Saturday, 28 November 2026 · AWS Office, Level 35, Mid Valley City, Kuala Lumpur · Submit by 3:30 PM MYT.** [Participant handbook, pp. 1–2, 10](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#10) · [Submission portal](https://hackathon.convoai.club/sign-in)

## Geektar · Track 2, Best Innovation

**Team concept.** Geektar is a pocket air guitar for learners who cannot afford a full-size guitar or want to practise away from theirs. The left hand selects a chord on an Espressif ESP-Mosaico (ESP32-S31). The right hand strums an M5Stack Cardputer-Adv. An Agora voice coach cues a song passage, reviews what the learner played and helps them retry a difficult change. Portability can be shown on camera. A price comparison will need an estimated parts cost.

**What to prove to judges.** Let them hear a missed chord change, hear the coach identify the exact strum, then hear the learner fix it. Showing both hands and the expected and played chord gives judges a way to check the coach's feedback themselves. Physical execution, reliability and Agora integration account for **55 of 100 points** and are the first three tie-breakers. [Handbook, pp. 13–15](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#13)

### The two-minute demo

| Time | What the judge sees and hears |
|---|---|
| 0:00–0:15 | Show both handhelds. The learner asks, “Let's practise the chorus of *Perfect* by Ed Sheeran. Can you start me off?” |
| 0:15–0:30 | The coach acknowledges the request. The practice app plays a count-in and a short musical lead-in at the chosen tempo. |
| 0:30–0:55 | The learner plays a short phrase and deliberately holds the first chord one strum too long. Each right-hand stroke sounds the chord selected at that instant. Show the expected chord, played chord and stroke strength beside the hands. |
| 0:55–1:15 | The learner asks, “How did I do?” The coach uses the recorded attempt to name the missed change and give one cue, such as “You held the first chord through the downstroke in bar two. Make the change just before that stroke.” |
| 1:15–1:45 | Replay the same bars. The coach checks the new attempt. If the learner lands the change, it can say, “Yes, you had the new chord on the first downstroke that time.” |
| 1:45–2:00 | Show the two attempts side by side and identify which device supplied each measurement and how Agora retrieved it. |

### What the prototype needs to measure

- **Left hand.** The Mosaico has a six-axis motion sensor and a touchscreen. One candidate is to map a few stable board tilts to chords and display the active chord. That measures a chord selection. Identifying which finger touched a particular string or fret would need finger-position input. The coach can still show a real guitar chord diagram and teach the target fingering. The team's intended gesture is an open design choice. [Espressif board guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/index.html)
- **Right hand.** The Cardputer-Adv has a BMI270 six-axis motion sensor. Start with one audible chord per deliberate stroke. Use the motion peak as a measure of relative strength and check that soft and strong strokes sound different. Test a return swing so the instrument plays exactly the strokes the learner intended. [M5Stack board guide](https://docs.m5stack.com/en/core/Cardputer-Adv)
- **Sound and timing.** A proposed demo setup uses a laptop to play both the musical lead-in and the learner's chords. Use the same playback clock to time each strum and associate it with the selected chord. The learner hears the result immediately, while the completed take remains available for review.
- **Coach.** Keep a short reference chart for the chosen arrangement of *Perfect*. When the learner asks for feedback, the Agora agent uses MCP to read the take and explain one change to practise. Keep both attempts so the coach can check the retry. [Agora MCP guide](https://docs.agora.io/en/ai/build/tools/mcp-tools)

**First bench test.** Hold a chord on the Mosaico and make one gentle and one strong strum with the Cardputer. Change chord and repeat. Listen for four sounds, then inspect the four recorded events. Once those match the two hands, have the coach retrieve that take and describe one event correctly. This tests the interaction the rest of the demo depends on.

### Andrew's hardware and the Agora agent

Proposed setup for the remaining 2½ hours. A practice app on the demo laptop can hold one session in memory, make the sound and expose the MCP tools. Andrew can use whichever device transport already works. The handoff is the content of two events.

```mermaid
flowchart LR
    M[Mosaico] -->|chord selected| P[Practice app]
    C[Cardputer-Adv] -->|strum direction and strength| P
    P -->|play chord on each strum| S[Speaker]
    U[Learner] <-->|voice| A[Agora agent]
    A <-->|MCP · cue passage or read take| P
```

| Andrew sends | Practice app does |
|---|---|
| `{"kind":"chord","chord":"G"}` when the selection changes | Remember the active chord. |
| `{"kind":"strum","direction":"down","strength":0.72}` once per stroke | Sound the active chord and record it with the stroke direction, relative strength (0–1) and time on the playback clock. |

**Two tools for the agent.** Expose these names from the MCP server. The app handles every strum locally, so conversational latency stays out of the instrument.

| Tool | Contract |
|---|---|
| `start_practice(passage_id, …)` | Select a passage of the prepared arrangement. In listen mode, play the selected notes at the requested speed and repeat count. In practice mode (the default), cue the passage, open a fresh take, and return its `take_id`. Time zero is the first downbeat after the lead-in. |
| `review_take(take_id)` | Read that attempt. Return its status and strokes with expected chord, played chord, bar, beat, direction and strength. The chart supplies the targets. Only learner strokes count as observations. |

**Agora setup.** Configure a Streamable HTTP MCP endpoint reachable from Agora. In the REST agent configuration, set `properties.llm.mcp_servers` (or `properties.mllm.mcp_servers` for a multimodal agent), allow the two exact tool names above, and set `properties.advanced_features.enable_tools` to `true`. Attaching the endpoint and enabling invocation are separate settings. [Agora MCP configuration and SDK examples](https://docs.agora.io/en/ai/build/tools/mcp-tools)

**Coach instruction to paste**

> You coach the prepared arrangement of Perfect. When asked to demonstrate, call start_practice in listen mode using the requested section, notes, speed and repeats. Remember the selection so “those notes again” works. When the learner wants to try, cue the chord accompaniment for the selected bars in practice mode and remember the new take ID. When asked for feedback, call review_take for that ID and give one correction grounded in a recorded stroke. If the take contains no strokes, tell the learner what was captured.

**Test the conversation before the boards arrive.** Point the two tools at the [sample takes](fixtures/coach-takes.json). For the test passage `test-g-to-c`, have the stub return the next take ID on each start and the matching record on review. This is a synthetic G-to-C exercise. Load the team's *Perfect* arrangement for the filmed demo.

| Voice test | What a passing interaction sounds like |
|---|---|
| “Start the exercise,” then “How did I do?” | The agent reads `take-1` and identifies G on the first downstroke of bar two, where C was expected. |
| “Let me try again,” then “Did I get the change?” | It reads `take-2` and confirms the learner landed C on that stroke. |
| Start once more, then ask for feedback without playing. | It reads `take-3`, reports that it received no strums and offers another attempt. |

#### Let a judge choose any notes from Perfect

Prepare one arrangement of *Perfect*. Give each melody note a section, a one-based number within that section, a bar, a start beat, a pitch and a duration. Store the tempo and the guitar chord changes on the same timeline. Start with the chorus so the first usable passage matches the planned demo. Add other sections as they are prepared.

Give the coach a short index of the available sections, bar ranges and note counts. A judge could say “Play the third through sixth notes of the chorus twice at half speed.” The agent would send one call to `start_practice` with these arguments.

```json
{
  "passage_id": "chorus",
  "note_range": [3, 6],
  "speed": 0.5,
  "repeats": 2,
  "mode": "listen"
}
```

The player resolves the inclusive range against the score. A range of `[3, 3]` isolates one note. A `bar_range` can select whole bars, and omitting both ranges selects the whole passage. Slowing the phrase stretches its timing and sustains while preserving its pitches. If a request is outside the prepared material, return the available range so the coach can offer a playable selection.

**Hands-on trial.** Let the judge choose a bar in the chorus, hear it once, then ask “Just the last two notes, slower.” Next, invite them to strum the chords for that bar. Save the selected bar and tempo with their take. The coach can demonstrate each melody note and use the boards' chord and strum data to assess their accompaniment.

**Suggested use of the 150 minutes.** Spend 45 minutes in parallel on this voice test and Andrew's two sensor events, then 45 minutes joining them and getting two real takes. Reserve 30 minutes to rehearse and record the two-minute demo, and 30 minutes to finish the README, check the links and submit.

## Choose the award your demo can substantiate

Enter **exactly one track**. The choice locks at the submission deadline. All tracks use the same rubric. Ten teams advance to the final, and the top finalist in each track wins its award. There is no overall champion. [Handbook, pp. 11–12](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#11)

| Track | What the handbook asks for | Evidence to put on camera |
|---|---|---|
| Social Impact | A meaningful benefit for people, communities or the environment. | Show a specific person facing a barrier, then repeat the task with the device. Make the improvement visible or measurable. |
| Best Innovation | An original use case or an unexpected combination of physical and conversational AI. | Demonstrate the new capability. Identify what the combination of hardware and conversation lets the user do. |
| Best Human-AI Experience | Help a city council officer capture evidence and record findings during a shop inspection. The brief names licences, hygiene and signboards. Officers currently reconstruct findings later from memory and phone photos. | Capture two different findings on site, then open the resulting record and show that each finding points to the correct photo. Choose this track if inspections are genuinely the workflow. |

[Track briefs, pp. 4–5](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#4)

## What each judge can award

| Criterion | Weight | What to give the judge |
|---|---:|---|
| Physical AI & Technical Execution | 25% | A visible chain from a real-world input through the software to a device response or useful output. Point out what ESP-Mosaico does. |
| Integration & Use of Agora Technologies | 15% | Identify the actual Agora product and the step it powers. Show that step in the recording and label it on the architecture diagram. |
| Functionality & Reliability | 15% | Film one complete run. Rehearse resetting it and repeating it on the finals hardware. |
| Innovation & Creativity | 15% | Show the capability that makes this approach distinctive in the user's workflow. |
| Social Impact & Real-World Value | 15% | Name the beneficiary and demonstrate one concrete benefit. If you report a saving, measure it on the task you show. |
| Presentation & Demo | 15% | Let the viewer see the starting problem, the interaction and its result within two minutes. |

Judges rate each criterion from 0 to 5. Points equal the rating divided by 5 and multiplied by the weight. The team score is the average of judges' totals. Moving physical execution from 3 to 4 adds **5 points** to a judge's total. The same improvement on any other criterion adds **3**. Ties go to the higher average in physical execution, then reliability, then Agora integration. Judges settle and sign any remaining tie. [Handbook, pp. 13–15](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#14)

## Work backward from the screening

**Round 1 is an asynchronous review.** Two panels screen 20 teams each, with two or three judges per panel. Judges have about **3 min 15 sec per submission**. They review the artifacts without a live pitch and do not run the code. A full two-minute video leaves roughly 75 seconds for everything else. Put the video, the outcome and a small architecture diagram at the top of the README. [Handbook, pp. 11–13, 15](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#12)

**Suggested video cut.** Use the first 15 seconds to show whose task is difficult. Spend the next 75 seconds showing the user, device, conversation and outcome in one complete run. Use the last 30 seconds to show the result up close and explain the hardware and Agora steps the camera could not reveal.

**Submission checklist.** The handbook asks for all six items below. Open the repo and video in a private browser window before submitting so the judges can reach them. [Handbook, pp. 11–12, 15](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#11) · [Submission portal](https://hackathon.convoai.club/sign-in)

- [ ] One selected track
- [ ] Repository link
- [ ] README
- [ ] Demo video of **at most 2 minutes**
- [ ] Architecture overview
- [ ] Explanation of which Agora technologies the team used, where and why

## Event clock and equipment

| Kuala Lumpur time | Handbook schedule | Suggested team action |
|---|---|---|
| 9:00–11:00 AM | Check-in, briefing, partner talks, then hands-on workshop from 10:00 | Verify attendance, kit access and a working Agora session. |
| 11:00 AM–3:30 PM | Build window, with lunch 12:00–1:00 PM | Get one complete run working before adding peripherals. If taking the full lunch break, the build window gives you 3½ working hours. |
| 3:30 PM | Submission deadline | Aim to capture the working run by 2:45 and have an upload ready by 3:15. Both are suggested team targets. |
| 3:30–4:30 PM | Submission judging | Reset the hardware and rehearse the same flow live. |
| 4:30–5:30 PM | Finalist presentations | Each finalist gets exactly 3 minutes for pitch and demo, then 2 minutes for Q&A. Devices must be ready at the start of the slot. |
| 5:30–6:00 PM | Wrap-up and closing | The loan kit stays at the event. |

[Program and finals format, pp. 10–12, 15](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#10)

**Hardware and accounts.** The build instructions call for the ESP-Mosaico kit together with Agora Conversational AI and/or RTC. Organisers provide up to 40 kits for on-site use only. The handbook does not specify a policy on team-owned peripherals. If the design depends on extra hardware, confirm its use with an organiser while testing the kit. Each teammate needs Luma registration and its attendance QR code, plus membership in the Agora Discord. The handbook also asks teams to create an Agora account. [Handbook, pp. 3, 6, 11](https://www.canva.com/design/DAHaZPA1tVw/9AQni-Er5oBlhfzI521caQ/view#3) · [Agora Console](https://console.agora.io) · [Event Discord](https://discord.gg/Y8uamt6KNc)

**Build resources.** For the device, start with the Mosaico guide. For real-time voice, the handbook points to a server-side Agents SDK that connects speech recognition, a language model and speech synthesis in an Agora channel. It includes a Node.js/TypeScript quickstart and lists Python and Go SDKs as alternatives. [Mosaico guide](https://mosaico.ai/en/guide) · [Voice agent samples](https://github.com/AgoraIO-Conversational-AI/agent-samples) · [TypeScript SDK](https://github.com/AgoraIO/agora-agents-ts) · [Python SDK](https://github.com/AgoraIO/agora-agents-python) · [Go SDK](https://github.com/AgoraIO/agora-agents-go)
