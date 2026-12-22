# embedded_projects

A collection of embedded firmware projects. Each project lives in its own
folder with its code, its documentation and its scripts, and has its own
README.

## Projects

| Project                | What it is                                                                 | Status              |
|------------------------|----------------------------------------------------------------------------|---------------------|
| [km_dongle](km_dongle) | An open receiver that makes a Bluetooth LE keyboard appear as a plain USB keyboard, so it works in the BIOS. Runs on an nRF52840 Dongle. | Working on hardware |

More projects will be added to this table as they start.

## How the repository is organised

| Path             | Contents                                                          |
|------------------|-------------------------------------------------------------------|
| `<project>/app/` | The firmware source                                               |
| `<project>/doc/` | Guides and diagrams                                               |
| `<project>/scripts/` | Helper scripts, for example for flashing                      |
| `bin/`, `lib/`, `pyvenv.cfg` | A Python virtual environment for the build tools (not tracked) |

Large generated or downloaded material is not tracked: the Python
environment, each project's SDK workspace (for example `km_dongle/ncs/`) and
build output.

## Getting started

Create the Python environment once, in the repository root:

```
python3 -m venv .
source bin/activate
```

Creating the environment overwrites `.gitignore`; restore it with
`git restore .gitignore`. Then follow the README of the project you want to
build.

## Licence

GPL-3.0, see [LICENSE](LICENSE).
