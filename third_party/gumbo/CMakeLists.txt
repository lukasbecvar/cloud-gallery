# gumbo-parser 0.13.0 (Apache-2.0), vendored so that Windows and Android builds need no
# system package. Source: https://codeberg.org/gumbo-parser/gumbo-parser/archive/0.13.0.tar.gz
# (sha256 becf3433e86768b988c0c5508cd3f16409a92644ca230caf1cfe5b1363bf7007), src/ copied unchanged.
add_library(gumbo STATIC
    src/attribute.c src/char_ref.c src/error.c src/parser.c src/string_buffer.c
    src/string_piece.c src/tag.c src/tokenizer.c src/utf8.c src/util.c src/vector.c)
set_target_properties(gumbo PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
target_include_directories(gumbo PUBLIC src)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gumbo PRIVATE -w)   # third-party code: keep our build log clean
endif()
