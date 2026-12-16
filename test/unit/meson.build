tests = [
  'outputstream'
]

deps = [
  gio_dep,
  glib_dep,
]

foreach test: tests
  executable(
    test,
    test + '.c',
    include_directories: top_inc,
    dependencies: deps,
  )
endforeach

metatree_test = executable(
  'metatree',
  'metatree.c',
  include_directories: top_inc,
  dependencies: [libmetadata_dep],
)
test('metatree', metatree_test)
