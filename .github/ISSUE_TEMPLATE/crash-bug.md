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
*Example:* OptiScaler v0.9.5 + Fakenvapi 1.4.1 + Nukem 0.130 - OptiScaler version most important. If using a nightly build, give its date, e.g. nightly-20261113

#### GPU
*Example:*  RTX 4070Ti, RX 7800XT

#### OS 
*Example:*  Win 10/11, Linux

#### Used automated or manual install?
 - [ ] Automated
 - [ ] Manual

If on AMD/Intel and Automated, **used DLSS inputs**?
- [ ] Yes
- [ ] No

Also please mention in description which upscaler inputs are used (which upscaler you selected in game settings).

#### Did you check the [Wiki](https://github.com/optiscaler/OptiScaler/wiki) and [Compatibility List](https://github.com/optiscaler/OptiScaler/wiki/Compatibility-List)?
 - [ ] Yes
 - [ ] No

#### Please describe the issue and steps to reproduce it
*Example:* I am using DLSS in game settings and the game is crashing when switching to FSR4.

#### I have attached
 - [ ] OptiScaler.log _(set `LogToFile=true` in OptiScaler.ini, zip it if too big)_
 - [ ] Screenshot of game folder _(where you placed Opti)_
 - [ ] Screenshot of Opti overlay in-game _(opens with shortcut, default Insert)_
