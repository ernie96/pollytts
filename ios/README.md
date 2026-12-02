# Polly TTS for iOS

An iOS 16 app with a speech synthesis extension, so a Polly TTS voice can be chosen in VoiceOver and
Spoken Content. The app itself lists the voice it contains, has a text field and a Speak button for
testing, and says where in Settings to choose the voice.

Status: written and checked on Windows only. Nothing here has been compiled with Xcode or run on an
iPhone yet. The first run of the GitHub workflow is the first real compile of the Swift code and of
the C++ core for iOS. "Known problems" below lists what is still open.

## How it works

iOS does not allow JIT compilers, so the engines' 32-bit ARM code is translated to C before the
build (`aotgen`, see `docs/IOS_PLAN.md`) and compiled for the iPhone. The emulator core from
`host/src/emu` runs it inside the speech extension; there are no other processes.

Translated code only exists for the libraries it was made from, and those differ between voices
(each Ivona voice has its own engine libraries; neural voices have one library per language). So
each build is for a chosen set of voices of one engine, for example all 21 neural voices:

1. On Windows, `make_engine_inputs.py` packs those voices' engine libraries and coverage files
   into `pollytts-engine-NAME.zip`. No voice data goes into it.
2. You upload the zip to a release in a second, private GitHub repository that only holds these
   zips.
3. The `iOS` workflow, in the public repository with the source code, downloads the zip,
   translates the code, builds the app without signing it, and saves it as a workflow artifact
   inside an encrypted 7-Zip file, `PollyTTS-ENGINE-VOICE-unsigned.ipa.7z`.
4. On Windows, `add_voice.py` opens that file with your password and puts the voice's data into
   the .ipa.
5. A sideloading tool (Sideloadly or AltStore) signs it with your Apple ID and installs it.

## Rules for the data

- Voice data never goes into git or to GitHub. It is only added on your PC by `add_voice.py`.
- The engine zip contains Amazon's engine libraries, and the .ipa contains code translated from
  them. Neither may be readable by others:
  - the engine zips live only in the private repository;
  - the workflow keeps the translated code on the build machine and deletes it after compiling;
  - the .ipa is uploaded only AES-encrypted (file names too), because anyone can download the
    artifacts of a public repository. The password is the `IPA_PASSWORD` secret.
- Only the owner of the repository can start the workflow; it skips the build for anyone else.
- `ios/.gitignore` keeps `ios/engine_inputs/`, `*.zip` and `*.ipa` out of git.

## Setting up the two repositories

The public repository holds the source and runs the workflow; macOS build time is free for public
repositories. It needs these folders from this project: `host/src`, `android/app/src/main/cpp`,
`ios` and `.github/workflows/ios.yml`. It does not need `host/third_party` (the workflow fetches
Dynarmic and Boost itself), `bundle` or any build output.

The private repository, for example `ernie96/pollytts-engines`, only holds the release with the
engine zips. No workflow runs there, so it costs nothing.

In the public repository's settings (Settings, then "Secrets and variables", then "Actions"):

- Variable `ENGINE_INPUTS_REPO`: the private repository, for example `ernie96/pollytts-engines`.
- Secret `ENGINE_INPUTS_TOKEN`: a fine-grained personal access token with read-only access to
  "Contents" of the private repository and nothing else.
- Secret `IPA_PASSWORD`: a password of at least 12 characters. You type it again when adding a
  voice. Keep it somewhere safe; without it the downloaded .ipa can't be opened.

The workflow's first step stops with a message naming whichever of these is missing.

## Making the engine zip (Windows)

Coverage files are in `ios\engine_inputs\coverage`: `salli_a`, `vicki_a`, `nina_a` and `silke_a`
from the English corpus, and `VOICE_lang.txt` for one neural voice per language library, recorded
with that language's text from `tests\ios\lang` (written by `tests\ios\make_lang_corpora.py`).

One voice:

    python -I ios\make_engine_inputs.py en_us_salli24_a11y --cov ios\engine_inputs\coverage\salli_a.txt --cov ios\engine_inputs\coverage\vicki_a.txt
    python -I ios\make_engine_inputs.py eng.usa.nina --cov ios\engine_inputs\coverage\nina_a.txt --cov ios\engine_inputs\coverage\silke_a.txt

Several voices of one engine go into one build with `--name`; list the voice ids and give every
coverage file that covers their libraries. All 21 neural voices, from PowerShell:

    $voices = python -I packaging\voice_files.py bundle | Where-Object { $_ -match '\sneural\s' } | ForEach-Object { ($_ -split '\s+')[0] }
    $covs = Get-ChildItem ios\engine_inputs\coverage\*_lang.txt, ios\engine_inputs\coverage\salli_a.txt, ios\engine_inputs\coverage\vicki_a.txt | ForEach-Object { '--cov', $_.FullName }
    python -I ios\make_engine_inputs.py @voices --name neural-all @covs

This writes `ios\engine_inputs\pollytts-engine-NAME.zip` (Salli 9.4 MB, Nina 50 MB, neural-all
20.9 MB). The workflow's "Voice id" field takes NAME (`neural-all`).

For any other voice whose libraries no coverage file mentions, the script stops and names them. Add
`--record-coverage`: it speaks `tests\ios\corpus_a.txt` with that voice under
`host\build\polly_run.exe` (Unicorn backend, slow; several minutes) and includes the result. This
needs the normal Windows build in `host\build`, and for Ivona voices `polly_host` must have run once
so `%LOCALAPPDATA%\PollyTTS\ivona_files` exists. English neural voices other than Salli use the same
libraries as Salli, so Salli's zip and .ipa work for them too (`add_voice.py` checks this).

To list voice ids: `python -I packaging\voice_files.py bundle`.

## Uploading and running the workflow

With the GitHub command line tool (`gh`), from the project folder. Below, `ernie96/pollytts` is the
public repository and `ernie96/pollytts-engines` the private one.

Create the release in the private repository once, with the first zip:

    gh release create ios-engine-inputs --repo ernie96/pollytts-engines --title "iOS engine inputs" --notes "Engine libraries for the iOS build. Private." ios\engine_inputs\pollytts-engine-en_us_salli24_a11y.zip

Add or replace a zip later:

    gh release upload ios-engine-inputs --repo ernie96/pollytts-engines --clobber ios\engine_inputs\pollytts-engine-eng.usa.nina.zip

Start a build and wait for it:

    gh workflow run ios.yml --repo ernie96/pollytts -f voice=en_us_salli24_a11y
    gh run list --repo ernie96/pollytts --workflow ios.yml --limit 1
    gh run watch RUN_ID --repo ernie96/pollytts

Download the encrypted .ipa (it lands in a folder named after the artifact):

    gh run download RUN_ID --repo ernie96/pollytts

On the website instead: open the repository's "Actions" tab, choose "iOS" in the list of workflows,
then the "Run workflow" button. It opens a form with the edit fields "Voice id", "Release that holds
the engine inputs zip" (leave `ios-engine-inputs`) and "Compiler optimisation" (leave `-O2`), and a
second "Run workflow" button. When the run has finished, its page has an "Artifacts" section with a
link named `PollyTTS-ENGINE-VOICE-unsigned`, which downloads a zip holding the `.ipa.7z`.

Artifacts are kept for 14 days.

### Build time and cost

Not measured on GitHub yet. My estimate from compiling part of the translated code for arm64 with
the NDK's clang on this PC: the neural engine's translated C (about 450 MB) takes over an hour on
the 3-core macOS runner, and an Ivona voice longer. The workflow allows up to 340 minutes.

The workflow runs in the public repository, where GitHub-hosted macOS runners are free. (In a private
repository they would use the free plan's minutes at 10 times the Linux rate, about one or two builds
a month.) Choosing `-O1` for "Compiler optimisation" should build faster and run somewhat slower;
that has not been measured either.

## Adding the voice (Windows)

    python -I ios\add_voice.py PollyTTS-neural-en_us_salli24_a11y-unsigned.ipa.7z en_us_salli24_a11y
    python -I ios\add_voice.py PollyTTS-neural-neural-all-unsigned.ipa.7z all

Give one or more voice ids, or `all` for every voice in `bundle` whose engine files the .ipa has
translated code for. Files several voices use are added once. All voices of one .ipa must have the
same sample rate (neural 24000, Ivona 22050), because the extension plays them at one rate.

It asks for the password (the `IPA_PASSWORD` secret; nothing is echoed while you type), or reads it
from the environment variable `POLLYTTS_IPA_PASSWORD`. It needs 7-Zip installed. The decrypted .ipa
without a voice is only kept in a temporary folder.

This writes `PollyTTS-VOICE.ipa` for one voice, or `PollyTTS-NAME.ipa` (for example
`PollyTTS-neural-all.ipa`) for several, next to the input (`--out FILE` to choose). It copies the
voices' files from `bundle` (`--bundle DIR` for another folder) into the extension, writes the
voice list the app and extension read, and replaces any voices already in the .ipa. It refuses a
voice whose engine files differ from the ones the .ipa was built from, because that voice's code
was not translated and it could not speak.

Sizes: the voice data adds about 30 MB for Salli, 263 MB for Abbey and 434 MB for Nina. The
translated code adds roughly 60 MB for a neural voice; for one Ivona voice it is not known yet (193 MB
was measured for code covering three Ivona voices). The workflow log prints the extension's size.

## Installing (sideloading)

Both tools are Windows programs and need iTunes or the Apple Devices app for the USB connection.

Sideloadly: connect the iPhone with a cable and unlock it. In Sideloadly, choose the .ipa with the
"IPA" button (the file picker opens), enter your Apple ID in the "Apple account" field, and press
"Start". Sideloadly asks for the Apple ID password and, if set up, a two-factor code. On the iPhone,
open Settings, General, VPN & Device Management, select your Apple ID under "Developer App" and
choose "Trust". On iOS 16 and later, Developer Mode must be on as well: Settings, Privacy & Security,
Developer Mode (the phone restarts).

AltStore: install AltServer on Windows and AltStore on the phone as its site describes, then open
the .ipa from the "My Apps" tab of AltStore with the "+" button.

Limits of a free Apple ID (paid developer accounts do not have them):

- The signature expires after 7 days. The app and the voice then stop working until the .ipa is
  installed again (AltStore can refresh it over Wi-Fi while AltServer runs).
- At most 3 sideloaded apps can be active on a device at once; AltStore counts as one.
- At most 10 app IDs can be created per 7 days. This app uses 2: one for the app and one for the
  speech extension. Installing builds for several voices as separate apps uses 2 each.

## Choosing the voice

The app explains this on its main screen:

- VoiceOver: Settings, Accessibility, VoiceOver, Speech, Voice. Choose the language, then the voice.
- Speak Selection and Speak Screen: Settings, Accessibility, Spoken Content, Voices. Choose the
  language, then the voice.

Open the Polly TTS app once after installing: it asks the system to read the voice list again.
The first sentence after choosing the voice can take a few seconds while the engine starts.

## Files

- `project.yml`: XcodeGen project; CI generates `PollyTTS.xcodeproj` from it.
- `App/`: the host app (SwiftUI).
- `Extension/`: the speech extension (`AVSpeechSynthesisProviderAudioUnit`).
- `core/`: the C interface Swift calls (`polly_ios.h`), statically linked TensorFlow Lite lookup,
  and a stand-in for Android's log header (the engine handling is `android_engines.cpp`, shared
  with the Android build).
- `CMakeLists.txt`: builds the C++ core as static libraries from `host/src` and `android/`.
- `aotgen/CMakeLists.txt`: builds only `aotgen` (no Unicorn), for CI.
- `ci/run_aotgen.py`: runs `aotgen` on an engine zip in CI.
- `make_engine_inputs.py`, `add_voice.py`: the two Windows steps above.
- `tests/test_add_voice.py`: `python -I -m unittest discover -s ios/tests -v`.

## Known problems and open questions

- Not built or run on iOS yet (see Status).
- Memory: other developers report that iOS ends speech extensions at around 60 to 80 MB. The
  emulator maps voice files and libraries from the files instead of copying them (on Windows this
  halved private memory), and pages that come from files should not count the way copied memory
  does. Whether that keeps a voice under the limit on an iPhone has not been measured.
- The emulator reserves 4 GB of address space for the guest. Whether an extension may do that on
  iOS is not known.
- Translation is based on coverage of test sentences. Text that reaches code no coverage file saw
  stops the engine; the error, with the library and offset, is written to the system log
  (subsystem `land.melendez.pollytts.voice`), and nothing is spoken.
- Speech rate and pitch are read from the SSML the system sends (`prosody` rate and pitch). Whether
  VoiceOver's rate setting arrives that way has not been checked.
- One engine per .ipa: neural and Ivona voices need separate builds, and two installed copies of
  the app need different bundle IDs (Sideloadly can change them).
- TensorFlow Lite for the neural voices is version 2.17.0 from Google's iOS release; the Windows build
  uses 2.10.1. The model is expected to load in the newer version, but this is untested.
