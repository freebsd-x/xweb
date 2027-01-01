# ── sdk/xweb — FreeBSD-X's own web engine ─────────────────────────────────────
# Included via subdir('sdk/xweb') from the root meson.build.
# The engine proper needs no graphics: parsing, style and layout are testable alone.

xweb_inc = include_directories('include')

libxweb = static_library('xweb',
  'src/dom.cc',
  'src/url.cc',
  'src/encoding.cc',
  'src/picture.cc',
  'src/html_tokenizer.cc',
  'src/html_parser.cc',
  'src/xml_parser.cc',
  'src/css_parser.cc',
  'src/style.cc',
  'src/layout.cc',
  'src/raster.cc',
  'src/svg.cc',
  'src/focus.cc',
  'src/forms.cc',
  'src/web_crypto.cc',
  'src/script_worker.cc',
  'src/media_source.cc',
  'src/animation.cc',
  'src/query.cc',
  'src/script.cc',
  'src/script_prelude.cc',
  'src/script_dom.cc',
  'src/script_fetch.cc',
  'src/script_canvas.cc',
  'src/script_webgl.cc',
  'src/script_audio.cc',
  'src/web_audio.cc',
  'src/js/lexer.cc',
  'src/js/parser.cc',
  'src/js/runtime.cc',
  'src/js/vm.cc',
  'src/js/jit.cc',
  'src/js/builtins.cc',
  'src/js/regexp.cc',
  'src/js/regexp_builtins.cc',
  'src/js/coroutine.cc',
  'src/js/async.cc',
  'src/js/modules.cc',
  'src/js/date.cc',
  'src/js/typedarray.cc',
  'src/js/es_prelude.cc',
  'src/js/wasm.cc',
  'src/js/wasm_builtins.cc',
  'src/js/proxy.cc',
  'src/js/bigint.cc',
  'src/js/bigint_builtins.cc',
  include_directories : [xweb_inc, include_directories('../../include')],   # (shared/idb_locks.h)
  # WebGL's headers only: libEGL is opened at run time (script_webgl.cc).
  dependencies : [xraster_dep, egl_dep.partial_dependency(compile_args : true), glesv2_dep.partial_dependency(compile_args : true)],
)

xweb_dep = declare_dependency(link_with : libxweb, include_directories : xweb_inc, dependencies : [xraster_dep, libcrypto_dep, dependency('zlib'), dependency('threads')])
xweb_root_inc = include_directories('../../include')

# Runs scripts on our JavaScript engine.
xjs = executable('xjs', 'tools/xjs.cc', dependencies : [xweb_dep])

# Prints a page's parsed document.
xweb_dump = executable('xweb_dump', 'tools/xweb_dump.cc', dependencies : [xweb_dep])

# Measuring with the fonts we draw with.
libxweb_text = static_library('xweb_text',
  'src/text_measurer.cc',
  dependencies : [xweb_dep, xrender_dep, freetype_dep, harfbuzz_dep, fontconfig_dep],
  include_directories : include_directories('../../include', '../xrender/include'),
)
xweb_text_dep = declare_dependency(link_with : libxweb_text, dependencies : [xweb_dep, xrender_dep])

# Prints every element's box; scripts/xweb-compare.py checks them against Chromium.
xweb_layout = executable('xweb_layout', 'tools/xweb_layout.cc',
  dependencies : [xweb_text_dep, freetype_dep, harfbuzz_dep, fontconfig_dep, libpng_dep, vulkan_dep],
  include_directories : include_directories('../../include', '../xrender/include'),
)

# The first screenful painted on the CPU, without text; scripts/xweb-pixels.py checks
# it against Chromium's.
xweb_paint = executable('xweb_paint', 'tools/xweb_paint.cc',
  dependencies : [xweb_text_dep, freetype_dep, harfbuzz_dep, fontconfig_dep, libpng_dep, vulkan_dep],
  include_directories : include_directories('../../include', '../xrender/include'),
)

# The html5lib conformance suite, run against the parser (tests/html5lib, known gaps
# listed in tests/html5lib_known_failures.txt).
test('xweb html5lib',
  executable('xweb_html5lib_test', 'tests/html5lib_runner.cc', dependencies : [xweb_dep]),
  args : [meson.current_source_dir() / 'tests' / 'html5lib', meson.current_source_dir() / 'tests' / 'html5lib_known_failures.txt'],
  suite : 'unit',
)

# The gtest unit tests (none with -Dtests=disabled).
if gtest_dep.found()
  foreach unit : [['css', 'css_parser_test.cc'], ['style', 'style_test.cc'], ['layout', 'layout_test.cc'], ['fuzz', 'fuzz_test.cc'], ['html', 'html_parser_test.cc'], ['url', 'url_test.cc'], ['encoding', 'encoding_test.cc'], ['paint', 'paint_test.cc'], ['forms', 'forms_test.cc'], ['focus', 'focus_test.cc'], ['js', 'js_test.cc'], ['script', 'script_test.cc'], ['media', 'media_source_test.cc'], ['audio', 'web_audio_test.cc']]
    test('xweb ' + unit[0],
      executable('xweb_' + unit[0] + '_test', 'tests/unit' / unit[1], dependencies : [xweb_dep, gtest_dep], include_directories : xweb_root_inc),
      suite : 'unit',
      # (js: about 40 s optimised, ~120 s at -O0 in a folder made before -O1 became the
      # default, 2026-12-18: there, more time, or it times out on a busy machine)
      timeout : unit[0] == 'js' and get_option('buildtype') == 'debug' ? 480 : 120,
    )
  endforeach
endif
