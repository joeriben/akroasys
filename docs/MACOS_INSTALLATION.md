# macOS Installation

`akroasys-macOS-Installer.pkg` installs `akroasys.app` into `/Applications` and
creates a shared support folder under:

- `/Library/Application Support/T5ynth/models`

Presets are not installed by the .pkg at all: the "UCDCAE AI Lab" bank is
downloaded on demand — open the Preset Manager and click "Update Library"
(a first launch with an empty library shows a dialog pointing there). The
bank lands in the per-user preset directory `~/Library/T5ynth/presets/`.

Releases after 3.2.0-beta.0 are signed with an Apple Developer ID and notarized
by Apple. macOS opens them without a change to the security settings.

## Install steps

1. Download `akroasys-macOS-Installer.pkg`.
2. Double-click the package. If macOS asks whether you want to open it, confirm.
3. Complete the installer. Enter your admin password when prompted.
4. Open `akroasys.app` from `/Applications`.

## Versions up to and including 3.2.0-beta.0

These versions are not signed or notarized, so macOS blocks them until you allow
them once.

If macOS blocks the installer:

1. Double-click the package once and close the warning.
2. Open `System Settings > Privacy & Security`.
3. Scroll to the security message mentioning `akroasys-macOS-Installer.pkg`.
4. Click `Open Anyway`, and enter your admin password if prompted.
5. Complete the installer.

If macOS then blocks the app on first launch:

1. Try to open `akroasys.app` once from `/Applications`.
2. Open `System Settings > Privacy & Security`.
3. Scroll to the security message mentioning `akroasys.app`.
4. Click `Open Anyway`, and confirm once more if macOS asks again.

After that first approval, akróasys should launch normally.

On some older macOS versions, you can also right-click the `.pkg` or
`akroasys.app` and choose `Open` instead of using the `Privacy & Security`
panel.
