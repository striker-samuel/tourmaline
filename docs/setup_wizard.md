# Tourmaline project setup wizard

The wizard runs `Project init` to create a project. The native Project executable owns the project GUID and `project.tourproj`.

## Windows installer (recommended)

A Windows packaging pipeline is provided in
`packaging/build_windows_installer.ps1`. It produces an Inno Setup installer
containing a standalone wizard, the native
`Project.exe` runtime and its dependencies. The installed wizard
does not require a separate Python installation.

**Packager prerequisites:** Build Tourmaline's native Project CLI for Windows
first. On the build machine install Python 3.10+ and Inno Setup 6. The packaging
script installs PyInstaller into the build Python unless told otherwise.
Invoke from the repository root:

~~~powershell
powershell -ExecutionPolicy Bypass -File packaging/build_windows_installer.ps1 -NativeBinDir out/build/x64-Release
~~~

The generated installer is under `out/installers/TourmalineSetup-Windows.exe`.
**This repository contains the installer recipe, not a prebuilt signed EXE.**
The packager copies the supplied native output directory, so its binaries
must be suitable for redistribution with the matching Project executable.
Check DLL dependencies and sign the installer before public distribution.

After installation choose **Tourmaline Setup Wizard** from Start Menu.
Supply a project name and destination. Before building the generated recipe,
author or import the scene it references.

## Publish the Windows installer through GitHub Releases

The repository includes `.github/workflows/windows_setup_release.yml`.
It builds the native Windows `Project.exe`, packages the standalone wizard
and native runtime with Inno Setup, and produces two release assets:

- `TourmalineSetup-Windows.exe` — distributable x64 installer
- `SHA256SUMS.txt` — SHA-256 checksum for installer verification

**After merging the setup wizard PR locally to `master`**, push your merge
commit and then create a unique version tag on the commit you want released:

~~~powershell
git checkout master
git pull --ff-only
git tag setup-v0.1.0
git push origin setup-v0.1.0
~~~

The `setup-vMAJOR.MINOR.PATCH` tag triggers the Windows release workflow.
When its build succeeds, GitHub creates a **draft** Release with the installer,
checksum, and the release notes from `docs/windows_setup_release_notes.md`.
Review the attached EXE, test it on a clean Windows VM, then manually publish
that draft on GitHub. The workflow does **not** merge your local branches or
automatically publish a release publicly.

After the workflow file is merged into the default branch, you can build
a preview **without creating a release**: open GitHub Actions, select
**Tourmaline Windows setup release**, and choose **Run workflow** on the
desired branch. Download the resulting installer and checksum from that
workflow's artifacts (retained for 30 days).

The GitHub-hosted Windows build needs external SDK/dependency downloads,
matching the repository's normal Windows CI. It is expected to run on a Windows
runner, not Linux. The build script can also be invoked locally before tagging.
The installer isn't signed automatically; review redistribution/licensing and
code-signing requirements before publishing.

## Linux / headless script

Python 3.10+ and a built native `Project` executable are required. There is no
Linux GUI installer or packaging dependency.

~~~bash
sh setup_tourmaline.sh
# or fully noninteractive:
python3 tools/setup_wizard.py --name "My Game" --path ~/games/my-game \
  --project-exe out/build/linux-Release/Project
~~~

## Developer checks

~~~bash
python3 -m unittest discover -s tools/tests -p test_setup_wizard.py -v
python3 -m compileall -q tools/setup_wizard.py
~~~
