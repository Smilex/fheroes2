# macOS

This directory contains scripts and configuration files for managing fheroes2 on macOS:

* `Brewfile`: Defines the basic development dependencies required to build fheroes2, including SDL2 and related libraries
* `Brewfile.app_bundle`: Additional dependencies needed for creating macOS application bundles
* `cleanup_app_bundle_files.sh`: A utility script to clean up fheroes2 application data from the user's home directory
* `create_share_bundle.sh`: Builds a self-contained `fheroes2.app` with bundled dynamic libraries, ad-hoc signs it,
  and creates a shareable ZIP archive with launch and demo-data instructions

These files are used during development and deployment of fheroes2 on macOS systems.
