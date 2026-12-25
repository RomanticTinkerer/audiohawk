# Changelog

## 0.6.0 - 2026-12-25

Mostly fixes, from a bug hunt across the whole app. Music now builds on your speakers' own sound, and Centre Punch lands where laptop speakers can play it.

### Changed
- Music keeps your speakers' own sound and adds punch and width on top. It used to come out quieter, narrower and thinner than the speakers on their own. It now runs a flat EQ with only Stereo Image and Centre Punch
- Centre Punch shapes the upper bass around 265 Hz. It used to work below 150 Hz, which laptop speakers barely play, so the extra punch never reached you. In Music and Mood it also stopped ducking the rest of the mix and trimming the tail of each hit
- Smart Boost also gives back the volume the EQ takes for headroom, so turning AudioHawk on doesn't make things quieter, and 200% is exactly twice the level of 100%
- Stereo Image keeps the bass under its Mono Bass setting in mono, as the setting says, and doesn't add extra width just above it anymore
- The output soft clip starts 1 dB under the ceiling instead of 4 dB, so only peaks within 1 dB of full scale get rounded off
- Notifications and other system sounds go through AudioHawk, so they don't play louder while Smart Boost has raised the speakers
- Picking a profile keeps your Volume Boost
- Switching an Advanced effect on or off, or jumping one of its sliders, fades over 10 ms instead of clicking
- A fresh install or a reset applies the selected profile's effects, not just its name
- The packages list the library versions they need, so apt and dnf refuse to install them where they can't run. This build needs glibc 2.43 and libadwaita 1.7 or newer

### Fixed
- Smart Boost could leave the speakers louder than you set them after plugging headphones in and out, after a WirePlumber restart, or when AudioHawk was stopped with Ctrl+C or by closing its terminal. It now writes down what it raised for each output before it touches the speakers, and undoes it when you quit or turn it off, or at the next start after a crash
- Turning AudioHawk on no longer makes sounds that still play straight to the speakers jump in volume
- Opening AudioHawk a second time doesn't start a second engine that could undo Smart Boost, and `--quit` doesn't start one either
- A failed or interrupted save, for example on a full disk, could empty a settings file. Every save now writes a new file and swaps it in
- Changing the profile or the intelligent mode keeps your Custom EQ curve
- Sleep and Study keep their treble cut again
- A broken value in a settings file, such as `nan`, can't silence the output anymore, and one bad sample from an app no longer breaks the sound until a restart
- Turning an effect back on, or leaving A/B, no longer replays old audio, and Gain Match starts again from 0 dB
- Turning per-app chains back on keeps each app's own chain
- Routing comes back by itself after WirePlumber restarts, and a virtual sink's own stream is never routed back into AudioHawk
- Pressing Reset while the Manage dialog was open could crash the app
- Negative pitch values were saved one step off, and -15 couldn't be reached
- On AppImage, a failed update download counted as a success and restarted the app, and autostart pointed at a temporary folder that's gone after a reboot
- The tarball installer loosened system folder permissions and couldn't update while AudioHawk was running
- Icon temp files are cleaned up on quit
- Sliders and the menu button have screen reader labels
- A few memory leaks, a race between the settings and the audio thread, and loose folder permissions in the rpm

## 0.5.6 - 2026-12-08

More power for the centre. Kicks and snares lost most of their punch on the way out, so this release fixes the output stage and rebuilds Centre Punch.

### Added
- Smart Boost: Volume Boost now raises your speaker volume first, as far as it can go below 100%, and only boosts digitally past that. A digital boost pushes every kick into the limiter and flattens it, while the speaker volume is clean gain. The volume slider moves so you can see it, and AudioHawk takes the boost back when you quit, turn it off, change the boost or switch devices. It can't stack up after a crash either

### Changed
- Centre Punch is rebuilt with four controls. Thump shapes the kick and chest hit, Snap shapes the beater click and snare crack, Sustain sets how long the low hits ring, and Contrast briefly ducks everything around each centre hit so it lands harder without getting louder. Your old Punch settings reset to the new defaults
- The output limiter now rounds off short peaks with a soft clip before limiting, so a loud hit keeps its body instead of being turned down as a whole. Anything 4 dB or more below the ceiling passes untouched
- Music and Mood use the new Centre Punch

### Fixed
- AudioHawk now quits cleanly when the system shuts down or you log out, so the speaker volume is always handed back

## 0.5.5b - 2026-12-07

### Fixed
- A balance setting on the AudioHawk sink (one channel's volume lower than the other) used to reach the effects before they ran. Every centre effect then read the gap as side content, so one speaker got all the punch and the centre fell apart. Volume, balance and mute are now applied after the effects, like an amp's volume knob, so the effects always hear the mix exactly as the app sent it
- Turning the volume down no longer changes how the compressors and the centre effects react, since their thresholds now see the full signal

## 0.5.5 - 2026-11-26

More for the centre. The Centre tab grows from three effects to seven, and each new one works in its own way.

### Added
- Centre Priority: the sides dip only while the centre is busy, so a voice cuts through busy music or film effects. The centre itself is never touched. You pick the key frequency, threshold, how far the sides duck and how fast they come back
- Centre Density: parallel (New York) compression on the centre only. A squashed copy of the centre is blended under the dry one, so vocals get thicker and the middle feels fuller, while transients and the sides stay as they were
- Centre Lock: listens for sound that both ears truly share, in three bands, and lifts only that. A centred vocal gets the boost, while a guitar panned hard left adds to the centre but has nothing in common with the right ear, so it's left alone. Strictness sets how alike the two ears have to be
- Centre Balance: learns the left and right level of centred sound and slowly eases the image back to the middle. Useful for lopsided masters and headphones where one side is a bit louder. It also has a manual trim

### Changed
- The Centre tab now has two groups: Image (Focus, Lock, Balance, Priority, Anchor) and Impact (Punch, Density)
- Music adds Centre Lock and Centre Density, Movie/Video adds Centre Priority and Centre Lock, Mood adds Centre Density, and Casual and Study add Centre Balance. Game leaves the sides alone on purpose, since that's where footsteps are

## 0.5.0b - 2026-11-26

### Changed
- The Advanced tab bar is sorted by what each effect does, and every setting lives in exactly one tab: Centre, Tone, Dynamics, Space, Character, Cleanup, Chain and Monitor. Before, groups like Tone, Dynamics, Cleanup and Space were split across Enhancement, Fun and Processing
- Inside each tab the effects sit in small groups (for example Bass, Presence and Air, and Equalizer under Tone)
- Chain presets, processing order, A/B comparison and per-app chains moved to their own Chain tab, so Monitor now only shows the meters and the spectrum
- The tab bar scrolls sideways on narrow windows instead of getting cut off

## 0.5.0 - 2026-11-26

The Centre Focus Update. The last few releases spent a lot of time on stereo width, and the centre got left behind. That's where a mix keeps its vocals, kick, snare and bass, so this release gives it some love.

### Added
- Centre Focus (Advanced, new Centre group): turns the centre up or the sides down, with a presence lift that only touches the centre. Vocals come forward without making cymbals and wide guitars harsh
- Centre Punch: a transient shaper that only works on the centre below a focus frequency, so kick and snare hit harder while the stereo room around them stays the same
- Centre Anchor: keeps reverb, crossfeed and the other Space effects out of the centre. The sides keep all their width and tail, and the middle stays dry and solid

### Changed
- Music, Movie/Video, Game, Casual and Mood now use the centre effects. Movie/Video lifts dialogue in the centre and keeps the hall reverb off it, Mood keeps its room and width around a dry centre, and Music gets a bit more kick and vocal
- The Headphones and Movie Night Advanced presets now turn on Centre Anchor, and Movie Night also turns on Centre Focus

## 0.4.1b - 2026-11-22

### Added
- New Classes listening profile: speech-focused curve, dialogue enhancement, leveler, noise reduction, compression, de-esser and mono summing for lectures and online classes

## 0.4.1 - 2026-11-22

### Added
- New Study listening profile: low-fatigue curve with gentle mids, soft highs, leveler, gentle compression, crossfeed and de-esser for long focus sessions
- New Sleep listening profile: dark and soft with rolled-off treble, reduced sub bass, low ceiling limiter, leveler, compression and crossfeed for falling asleep

### Changed
- Listening profiles now tune basic effects and Advanced settings in addition to the EQ curve. Choosing a profile configures the full sound profile
- Profile descriptions now use clean punctuation without em dashes

## 0.4.0 - 2026-11-19

### Changed
- Advanced tab: every effect now has its own controls in real units instead of one 0 to 100 amount. The compressor has threshold, ratio, attack, release, knee and makeup gain. The reverbs have size, decay time, high cut and wet level. The parametric EQ has frequency, gain and Q for each band, and so on for all 39 effects, 134 controls in total
- Each control has a slider plus a number box for exact values, a tick at its default, and every effect has a reset button. Click an effect to open its controls
- Old Advanced settings keep which effects were on. The old amounts don't map onto real units, so the controls start at their defaults

### Fixed
- The tray icon comes back when the bar or shell restarts (waybar reload, Quickshell, AGS), or when it starts after AudioHawk
- Saturation effects (Exciter, Analog Warmth, Tube, Tape, Distortion) flipped the negative half of the wave, which sounded harsh and added a constant offset. They saturate properly now
- Sliders that did nothing now work: De-Esser, Dynamic Treble, Transient Shaper, True Peak Limiter, DC Offset Removal and 3D Spatial Audio
- Spectral Gate worked backwards (higher settings gated less). It has a normal threshold, range and release now
- Resonance Tamer and Dynamic EQ act on their own band instead of turning the whole signal down
- Noise Reduction and Spectral Gate follow the level of each band instead of chopping single samples, which used to add distortion
- Effects no longer share filter memory, so turning two related effects on together (both exciters, both multi-band effects, or the stereo width effects) doesn't corrupt either one
- Tape wow bends the pitch like a real tape instead of wobbling the volume, vinyl crackle is an occasional click instead of constant noise, and Lo-Fi no longer adds an offset
- DC Offset Removal stays stable at 192 kHz

## 0.3.5b - 2026-11-07

### Changed
- Updates install on their own now, with no password. The `.deb` and `.rpm` ship a small update helper plus a polkit rule that lets the person at the desktop run just that helper. AudioHawk restarts the way it was running, so a login update stays hidden in the tray
- Updates install the package with the helper that's already on your system instead of running a script downloaded from the internet as root
- `install.sh` skips the download when you already have the latest version

### Fixed
- A broken apt hook somewhere else on the system no longer makes an update look failed when the package installed fine

## 0.3.5 - 2026-11-07

### Added
- Updates: AudioHawk checks GitHub for a new version each time it starts, including at login. The status shows in the top-left corner of the window, and a notification pops up if AudioHawk started hidden. Click **Update to x.y.z**, type your password, and it installs the new version and restarts
- AppImages update themselves in place, no password needed

### Changed
- The `curl ... install.sh | sudo sh` command installs the `.deb` on apt distros and the `.rpm` on dnf, zypper, or rpm distros, instead of always copying the tarball to `/usr/local`
- The `.deb` recommends `curl` and `pkexec`, which updates use

## 0.3.4 - 2026-11-07

### Added
- 11 new EQ presets in the Equalizer tab: Hip-Hop, R&B, Metal, Piano, Loudness, Spoken Word, Cinema, Gaming, Late Night, Small Speakers, and Bass Reducer

### Changed
- The chosen preset is saved by name, so adding presets later can't scramble it. Older configs still load, and Custom stays Custom

## 0.3.3 - 2026-11-07

### Fixed
- EQ and effects kick in right away at login. If PipeWire was still starting, AudioHawk used to flip the EQ switch off while audio still ran through it, so nothing matched until you poked a few buttons
- Switching outputs (headphones, Bluetooth, HDMI) while the EQ is on now moves the sound to the new device instead of leaving it on the old one
- Room and Hall reverb no longer bleed into each other or smear the left and right channels
- The stereo correlation meter reads 1.0 for mono audio (it used to top out at 0.5)
- The Advanced spectrum shows real per-band levels
- Gain match ramps smoothly instead of stepping once per audio block

### Changed
- Advanced tab: the mouse wheel scrolls the page instead of nudging sliders, tab titles show how many effects are on, touching a control switches the preset to Custom, and meters read in dB

## 0.3.2b - 2026-11-05

### Added
- About tab in the dock with the developers, GitHub contributors, and credits for the projects and papers AudioHawk builds on
- Reset Configs button in the top-right corner of every tab, plus a Reset Configs item in the tray menu. It asks first, then puts profiles, EQ curves, effects, Advanced settings, and per-app mappings back to their defaults. EQ power and start-on-login stay as they are

### Fixed
- The Work profile description shows up again (a stray `&` was breaking the label)

## 0.3.2 - 2026-11-05

### Fixed
- Flat EQ is really flat now: the hidden body/air filters and the fixed +3.6 dB makeup gain are gone, so audio passes through bit-exact
- The graphic EQ hits the curve it draws (+6 dB on every band used to come out as +10 dB)
- Pitch shifting no longer clicks, and turning it on or off fades instead of cutting
- Dragging sliders can no longer swap filters halfway through an audio block
- The Advanced limiter's true-peak check works and its gain moves smoothly

### Changed
- An automatic preamp keeps EQ and enhancer boosts from clipping, and a lookahead limiter replaces the soft clipper
- Output is quieter than 0.3.1 because boosts no longer clip; raise the system volume or Volume Boost to match
- Bass, mid, treble, and dialogue enhancers use honest levels; dialogue lifts only the center and bass gets a rumble filter
- The volume leveler rides loudness over seconds instead of pumping
- The Game profile favors footsteps and positional cues instead of heavy bass

## 0.3.1 - 2026-10-30

### Changed
- Advanced effects now use studio-grade DSP: Bauer bs2b HighEC crossfeed, ITU-R BS.1770-5 K-weighted loudness, soft-knee RMS compression, and a lookahead true-peak limiter
- Analog, tube, tape, and distortion use anti-aliased saturation so harmonics stay cleaner
- Dynamic bass, de-esser, multiband compressor, and transient shaper follow EasyEffects-style time constants
- Gain matching is smoothed over each block so it no longer pumps

## 0.3.0 - 2026-10-30

### Added
- Advanced dock tab with Enhancement, Fun, Processing, and Monitor pages
- Per-effect bypass and amount for tone, dynamics, loudness, stereo, cleanup, and space effects
- Fun character effects: analog warmth, vintage Hi-Fi, tape, tube, vinyl, distortion, lo-fi
- Room, hall, convolution reverb, 3D spatial, and stereo widening
- Monitor tools: spectrum, clip light, A/B compare, gain matching, CPU, chain presets, processing order, per-app chains

### Changed
- Advanced settings are grouped by category instead of one long list

## 0.2.0 - 2026-10-29

### Added
- System pitch control from -15 to +15 semitones (Settings; Equalizer must be on)
- Draggable equalizer curve view
- One-command curl installer and a binary tarball
- RPM and AppImage packages

### Changed
- GTK4 is the only UI. The Qt dashboard is gone
- System tray uses the full hawk SVG instead of a cropped PNG

## 0.1.0 - 2026-09-27

First packaged release: PipeWire equalizer, listening profiles, GTK and Qt UIs, stereo surround.
