xml2cpp = find_program('sdbus-c++-xml2cpp')

# Generated at build time from the MPRIS introspection XML, not checked in.
mpris_adaptor = custom_target(
  'mpris-adaptor',
  input: 'mpris.xml',
  output: 'mpris-adaptor.h',
  command: [xml2cpp, '--adaptor=@OUTPUT@', '@INPUT@'],
)

executable(
  'media-pipe-daemon',
  'main.cpp',
  'cdp.cpp',
  mpris_adaptor,
  dependencies: [dependency('sdbus-c++', version: '>= 2.0'), dependency('nlohmann_json')],
  install: true,
)
