project('navette', 'cpp',
  version: '0.2.2',
  meson_version: '>=1.3',
  default_options: ['cpp_std=c++23', 'warning_level=2', 'buildtype=release'],
)

add_project_arguments('-Wno-missing-field-initializers', language: 'cpp')

conf = configuration_data()
conf.set_quoted('NAVETTE_VERSION', meson.project_version())
configure_file(output: 'navette_config.h', configuration: conf)

# toml++ is used header-only, so the package needs it to build but not to run (some
# distributions ship it as a shared library too).
toml_dep = dependency('tomlplusplus').partial_dependency(includes: true)
add_project_arguments('-DTOML_HEADER_ONLY=1', language: 'cpp')
core_deps = [dependency('glib-2.0'), dependency('gio-2.0'), dependency('json-glib-1.0'), dependency('libcurl'),
  dependency('libsecret-1'), toml_dep]
core_lib = static_library('navette-core', ['src/sync.cpp', 'src/config.cpp', 'src/journal.cpp', 'src/term.cpp'],
  dependencies: core_deps)
core_dep = declare_dependency(link_with: core_lib, include_directories: include_directories('src'),
  dependencies: core_deps)

navette = executable('navette',
  ['src/main.cpp', 'src/daemon.cpp', 'src/tui.cpp'],
  dependencies: [core_dep, dependency('ncursesw'), dependency('threads')],
  install: true,
)

install_data('data/navette.service', install_dir: get_option('prefix') / 'lib/systemd/user')
install_data('data/local.navette.Sync.desktop', install_dir: get_option('datadir') / 'applications')
install_data('data/local.navette.Sync.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('LICENSE', install_dir: get_option('datadir') / 'licenses/navette')

test('sync', executable('sync-test', 'tests/sync.cpp', dependencies: [core_dep]))
test('config', executable('config-test', 'tests/config.cpp', dependencies: [core_dep]))
python = find_program('python3', required: false)
if python.found()
  test('end-to-end', python, args: [files('tests/end_to_end.py'), navette], timeout: 120)
endif
