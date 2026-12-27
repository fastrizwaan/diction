# Diction

**Look up a word in all your dictionaries at once.**

Diction is a dictionary app for Linux, made with GTK 4 and libadwaita. It comes with an English dictionary, and opens the dictionary files you already have, even hundreds of them. Your dictionaries work without an internet connection.

![A word in the dictionary that comes with Diction](screenshots/word.png)

| | |
|---|---|
| ![Wikipedia below the definition](screenshots/wikipedia.png) | ![Dark style](screenshots/dark.png) |

## Features

- **Many dictionaries, one page.** Results appear while you type. Group dictionaries, for example by language, and search only one group.
- **English dictionary included.** [Open English WordNet](https://en-word.net/) 2026: 127,000 words with definitions, examples, synonyms and antonyms.
- **Wikipedia** below the definitions. It needs an internet connection, and you can turn it off.
- **Full-text search** inside the definitions.
- **Pictures and pronunciations**, when a dictionary has them.
- **Look up words from other apps.** Select or copy a word, and a small window shows its definition.
- **GNOME search.** Type a word in the overview to see what it means. For the Flatpak, turn Diction on in **Settings → Search** first.
- **Favorites, history and random words.**
- **Light and dark style**, with hundreds of color themes.

## Install

Download a file for your computer from the [latest release](https://github.com/fastrizwaan/diction/releases/latest) (most computers are x86_64).

**AppImage**: allow the file to run, then open it. Nothing to install.

```bash
chmod +x Diction-*.AppImage
./Diction-*.AppImage
```

**Flatpak**, which also adds Diction to the GNOME search:

```bash
flatpak install --user ./Diction-*.flatpak
```

## Add dictionaries

Open **Preferences → Dictionaries**, then add a folder with dictionaries or import files. Diction prepares each dictionary once; after that it opens at once.

| Format | Files |
|---|---|
| StarDict | `.ifo` with `.idx`, `.dict` or `.dict.dz`, `.syn` |
| MDict | `.mdx`, `.mdd` |
| ABBYY Lingvo DSL | `.dsl`, `.dsl.dz` |
| Babylon | `.bgl` |
| Aard Slob | `.slob` |
| XDXF | `.xdxf`, `.xdxf.dz` |
| Dictd | `.index` with `.dict` or `.dict.dz` |
| SDictionary | `.dct` |
| ZIM (Kiwix) | `.zim` |

## Look up words from other apps

In **Preferences → System**, turn on **Clipboard Scan Popup**, or **Look Up Selected Text** for a keyboard shortcut (Super+Alt+L) that works while Diction is running (not in the AppImage). You can also set a keyboard shortcut in your system's settings for one of these commands:

```bash
flatpak run io.github.fastrizwaan.diction --scan   # the Flatpak
./Diction-*.AppImage --scan                        # the AppImage
diction --scan                                     # built from source
```

It looks up the selected or copied text. The version built from source needs `wl-clipboard` for this on Wayland.

## Build

### Flatpak

```bash
flatpak/install.sh
```

This needs `flatpak-builder` and the GNOME 51 runtime and SDK. It downloads WordNet and includes it.

### AppImage

`appimage/build-appimage.sh APP_TREE Diction.AppImage` makes it from the Flatpak build: `APP_TREE` is the `files` folder that `flatpak-builder` leaves in its build folder.

### From source

<details>
<summary>Packages needed on Debian or Ubuntu</summary>

```bash
sudo apt install build-essential meson ninja-build libgtk-4-dev libadwaita-1-dev libwebkitgtk-6.0-dev libglib2.0-dev libjson-glib-dev zlib1g-dev libarchive-dev libzstd-dev liblzma-dev libbz2-dev liblzo2-dev libxml2-dev libsqlite3-dev libsoup-3.0-dev wl-clipboard
```
</details>

<details>
<summary>Packages needed on Fedora</summary>

```bash
sudo dnf install gcc meson ninja-build gtk4-devel libadwaita-devel webkitgtk6.0-devel glib2-devel json-glib-devel zlib-devel libarchive-devel libzstd-devel xz-devel bzip2-devel lzo-devel libxml2-devel sqlite-devel libsoup3-devel wl-clipboard
```

On Silverblue or Kinoite, use a toolbox for this, or `rpm-ostree install`.
</details>

```bash
meson setup build
ninja -C build
sudo ninja -C build install      # to remove it: sudo ninja -C build uninstall
```

To include WordNet, download and unpack [`english-wordnet-2026.zip`](https://github.com/globalwordnet/english-wordnet/releases/tag/2026-edition), then give its folder to Meson:

```bash
meson setup build -Dwordnet="$HOME/Downloads/oewn2026"
```

## For developers

[docs/](docs/README.md) describes how Diction indexes, searches and shows dictionaries, and what is in each source folder.

To publish a release, set the version in `meson.build`, add a `<release>` to `data/io.github.fastrizwaan.diction.metainfo.xml`, push to `main`, then push a tag such as `v0.2.0`. GitHub Actions builds it and publishes the files.

## License

Diction is under the [GPL 3.0 or later](LICENSE).

The bundled dictionary is made from [Open English WordNet](https://en-word.net/) by the Open English WordNet team, under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). It is derived from [Princeton WordNet](https://wordnet.princeton.edu/), under the WordNet License.
