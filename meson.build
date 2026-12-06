project(
  'media-pipe',
  'cpp',
  version: '0.1.0',
  default_options: ['cpp_std=c++23', 'warning_level=3', 'buildtype=release', 'b_ndebug=if-release'],
  meson_version: '>= 1.1.0',
)

# One source tree, two build dirs (meson builds for one host per build dir):
#   meson setup build-win32 --cross-file cross/win32-clang-cl.ini   -> SMTC DLL
#   meson setup build-linux --native-file cross/linux-clang.ini     -> MPRIS daemon
if meson.get_compiler('cpp').get_argument_syntax() == 'msvc'
  add_project_arguments('/utf-8', language: 'cpp')
endif

if host_machine.system() == 'windows'
  subdir('src/smtc')
  subdir('src/notifications')
else
  subdir('src/daemon')
endif
