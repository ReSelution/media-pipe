cpp = meson.get_compiler('cpp')

shared_library(
  'windows.media.mediacontrol',
  'dllmain.cpp',
  name_prefix: '',
  vs_module_defs: 'exports.def',
  dependencies: [cpp.find_library('runtimeobject'), cpp.find_library('ws2_32')],
)
