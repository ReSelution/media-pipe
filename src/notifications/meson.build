cpp = meson.get_compiler('cpp')

# Not a Wine replacement: Wine has no implementation of these classes, so the
# bottle's registry gets ActivatableClassId entries pointing at this DLL.
shared_library(
  'media-pipe-notifications',
  'dllmain.cpp',
  name_prefix: '',
  vs_module_defs: 'exports.def',
  dependencies: [cpp.find_library('runtimeobject')],
)
