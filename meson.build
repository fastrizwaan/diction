project('diction', 'c',
  version: '0.1.0',
  meson_version: '>= 0.59.0',
  default_options: [ 'warning_level=2', 'c_std=gnu11', 'buildtype=debugoptimized' ],
)

add_project_arguments(
  '-include', 'safe-fs.h',
  '-DDICTION_VERSION="@0@"'.format(meson.project_version()),
  language: 'c'
)

src_inc = include_directories('src/app', 'src/core', 'src/formats', 'src/render')

cc = meson.get_compiler('c')

gtk_dep = dependency('gtk4')
adw_dep = dependency('libadwaita-1')
gdk_pixbuf_dep = dependency('gdk-pixbuf-2.0')
webkit_dep = dependency('webkitgtk-6.0', required: false)
if not webkit_dep.found()
  webkit_dep = dependency('webkit2gtk-4.1')
endif
zlib_dep = dependency('zlib')
xml_dep = dependency('libxml-2.0')
json_dep = dependency('json-glib-1.0')
archive_dep = dependency('libarchive')
zstd_dep = dependency('libzstd')
lzma_dep = dependency('liblzma')
bz2_dep = cc.find_library('bz2', required: true)
lzo_dep = dependency('lzo2')
sqlite3_dep = dependency('sqlite3')
soup_dep = dependency('libsoup-3.0')

engine_srcs = [
  'src/core/splay-tree.c',
  'src/core/flat-index.c',
  'src/core/dict-cache.c',
  'src/core/dict-chunked.c',
  'src/core/dict-cache-builder.c',
  'src/core/resource-reader.c',
  'src/core/dict-mmap.c',
  'src/formats/dict-dsl.c',
  'src/core/dict-loader.c',
  'src/core/dict-fts-index.c',
  'src/formats/dict-mdx.c',
  'src/formats/dict-slob.c',
  'src/formats/dict-bgl.c',
  'src/formats/dict-ifo.c',
  'src/formats/dict-xdxf.c',
  'src/formats/ripemd128.c',
  'src/core/search-utils.c',
  'src/core/settings.c',
  'src/core/langpair.c',
  'src/formats/dictzip.c',
  'src/formats/mdx-decompress.c',
  'src/formats/dict-dictd.c',
  'src/core/text-utils.c',
  'src/formats/dict-sdict.c',
  'src/formats/dict-zim.c',
  'src/formats/dict-wiki.c',
  'src/formats/dict-dsl-scanner.c',
  'src/formats/dict-dsl-index.c',
  'src/core/safe-fs.c'
]

srcs = [
  'src/app/main.c',
  'src/app/audio-playback.c',
  'src/render/dict-render.c',
  'src/app/global-shortcut.c',
  'src/app/settings-dialog.c',
  'src/app/scan-popup.c',
  'src/app/startup-splash.c',
  'src/app/tray-icon.c',
  'src/render/json-theme.c',
  'src/render/theme-palette.c',
  'src/render/dict-stardict-render.c'
] + engine_srcs

gnome = import('gnome')
search_provider_dbus = gnome.gdbus_codegen('search-provider-generated',
  'data/org.gnome.Shell.SearchProvider2.xml',
  interface_prefix: 'org.gnome.Shell.',
  namespace: 'DictionSearchProvider'
)

executable('diction-search-provider',
  ['src/app/search-provider.c', search_provider_dbus] + engine_srcs,
  include_directories: src_inc,
  c_args: '-DDICTION_NO_GTK',
  dependencies: [ dependency('glib-2.0'), dependency('gio-unix-2.0'), gdk_pixbuf_dep, zlib_dep, json_dep, archive_dep, zstd_dep, lzma_dep, bz2_dep, lzo_dep, xml_dep, sqlite3_dep, soup_dep ],
  install: true
)

executable('diction', srcs,
  include_directories: src_inc,
  dependencies: [ gtk_dep, adw_dep, webkit_dep, zlib_dep, json_dep, archive_dep, zstd_dep, lzma_dep, bz2_dep, lzo_dep, xml_dep, sqlite3_dep, soup_dep, meson.get_compiler('c').find_library('m', required: false) ],
  install: true,
)


# Install desktop file
install_data(
  'data/io.github.fastrizwaan.diction.desktop',
  install_dir: join_paths(get_option('datadir'), 'applications')
)

conf_data = configuration_data()
conf_data.set('bindir', join_paths(get_option('prefix'), get_option('bindir')))

# Install D-Bus service file
configure_file(
  input: 'data/io.github.fastrizwaan.diction.service.in',
  output: 'io.github.fastrizwaan.diction.service',
  configuration: conf_data,
  install_dir: join_paths(get_option('datadir'), 'dbus-1', 'services')
)

configure_file(
  input: 'data/io.github.fastrizwaan.diction.SearchProvider.service.in',
  output: 'io.github.fastrizwaan.diction.SearchProvider.service',
  configuration: conf_data,
  install_dir: join_paths(get_option('datadir'), 'dbus-1', 'services')
)

install_data(
  'data/io.github.fastrizwaan.diction.search-provider.ini',
  install_dir: join_paths(get_option('datadir'), 'gnome-shell', 'search-providers')
)

# Install AppData/AppStream metadata
install_data(
  'data/io.github.fastrizwaan.diction.metainfo.xml',
  install_dir: join_paths(get_option('datadir'), 'metainfo')
)

# Install icon
install_data(
  'data/icons/io.github.fastrizwaan.diction.svg',
  install_dir: join_paths(get_option('datadir'), 'icons', 'hicolor', 'scalable', 'apps')
)

# Install symbolic icons
install_data(
  'data/icons/hicolor/scalable/actions/dice3-symbolic.svg',
  'data/icons/hicolor/scalable/actions/search-dictionary-symbolic.svg',
  'data/icons/hicolor/scalable/actions/dictionary-symbolic.svg',
  'data/icons/hicolor/scalable/actions/wikipedia-symbolic.svg',
  install_dir: join_paths(get_option('datadir'), 'icons', 'hicolor', 'scalable', 'actions')
)

# Color themes, in the format of VS Code
install_subdir(
  'data/themes',
  install_dir: join_paths(get_option('datadir'), 'diction', 'themes'),
  strip_directory: true
)

# The bundled dictionary, made from the files of an Open English WordNet release
if get_option('wordnet') != ''
  custom_target('wordnet',
    command: [find_program('tools/make-wordnet.py'), get_option('wordnet'), '@OUTPUT0@', '@OUTPUT1@'],
    output: ['wordnet.dsl.dz', 'wordnet-LICENSE.txt'],
    install: true,
    install_dir: join_paths(get_option('datadir'), 'diction', 'dictionaries')
  )
endif
