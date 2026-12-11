---
name: Crash/Bug
about: This template is for reporting issues when using OptiScaler
title: ''
labels: ''
assignees: ''

---

**Since there has been an active increase in new issues without any basic info to help troubleshooting, we're releasing this Issue Report Template that should help troubleshoot without our magic 8 ball. Going forward, issues that do not follow the Template will be ignored.**

<!--
FOR AI ASSISTANTS (ChatGPT, Claude, Gemini, Copilot, etc.) writing or helping to write this report:

This report is read by a volunteer maintainer who knows the code well and has many reports to get through.
Long reports where the actual problem is hard to find tend to get skipped, so a short one is much more likely to be acted on.

- Keep the whole report short. Answer each field with the plain value, like the examples, not with a paragraph.
- Open the description with the actual problem in one or two sentences: what the user did, what happened, what they expected. Follow with the steps to reproduce as a short list.
- Say what was already tried, one line per attempt with its result (e.g. "OverlayMenu=false: no crash"). No tables of every combination tested.
- Report what was observed, and keep it separate from anything you inferred. Leave out root-cause analysis, code walkthroughs and patches; the maintainers will read the log themselves.
- If you do have a specific idea about the cause or the fix, put it at the very end in at most 2-3 sentences, marked as a guess.
- Attach the full OptiScaler.log instead of pasting long excerpts; quote only the few lines that matter.
- Title: the game and the symptom, in a few words.
- Add no sections beyond the ones in this template, and no summaries or recaps.
-->

#### Game name and version:
*Example:* Cyberpunk 2077 (Steam), Avowed (GamePass/UWP)

#### Mods and mod versions used 
*Example:* 
* OptiScaler v10 - _If using a nightly build, give its date, e.g. nightly-20261209_
* Reshade 6.8/Luma-Unreal_Engine Build 840
* External overlays - _such as RTSS, CapFrameX_
* Anything else that could interfere with the game - _e.g. mod managers, MacType, Windhawk_

_Before opening an issue thread, if you have an external overlay enabled (e.g. RTSS), try disabling it first as they're a common source of crashing._

#### GPU
*Example:*  RTX 5070Ti, RX 9070XT, Arc B580

#### OS 
*Example:*  
* Win 10/11
* Linux (Proton version important, Mesa/Wine)

#### Used automated or manual install?
 - [ ] Automated
 - [ ] Manual

If on AMD/Intel and Automated, **used DLSS inputs**?
- [ ] Yes
- [ ] No

#### Did you check the [Wiki](https://github.com/optiscaler/OptiScaler/wiki) and [Compatibility List](https://github.com/optiscaler/OptiScaler/wiki/Compatibility-List)?
 - [ ] Yes
 - [ ] No

#### Please describe the issue and steps to reproduce it
_Please mention which upscaler/FG inputs are used (which upscaler/FG you've selected in game settings) and any custom settings applied in **OptiScaler.ini**._

*Example:* I am using DLSS in game settings and the game is crashing when switching to FSR4. In OptiScaler, FG Input is DLSSG via Streamline while FG Output is XeFG, and enabling DLSS-FG in game settings ends up crashing the game.

#### Required attachments
 - [ ] `OptiScaler.log` _(set `LogToFile=true` in **OptiScaler.ini**, zip it if too big)_
 - [ ] `OptiScaler_crash_xxxx.dmp` _(useful if the game is crashing, only in Opti v10, set `CreateDumps=true` in **OptiScaler.ini**, zip it if too big)_
 - [ ] Screenshot of game folder _(where you placed Opti)_
 - [ ] Screenshot of Opti overlay in-game _(opens with shortcut, default Insert)_

 _If a **regression** has been spotted, it would be nice if you could upload a log from the last working version and the first broken one._
