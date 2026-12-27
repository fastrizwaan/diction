#!/bin/sh
# Builds the Flatpak from this folder's sources and installs it for this user.
set -e
cd "$(dirname "$0")"
flatpak-builder --user --install --force-clean --disable-rofiles-fuse \
    build-dir io.github.fastrizwaan.diction.yaml
