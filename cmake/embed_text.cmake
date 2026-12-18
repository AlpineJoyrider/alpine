# Writes OUTPUT, a C++ source that defines `extern const std::string_view NAME` holding the
# text of INPUT. The text is split into raw string literals of at most 4000 bytes, since MSVC
# limits the length of one literal.
file(READ "${INPUT}" text)
string(LENGTH "${text}" length)
set(pieces "")
set(offset 0)
while(offset LESS length)
  string(SUBSTRING "${text}" ${offset} 4000 piece)
  string(APPEND pieces "    R\"alpine_text(${piece})alpine_text\"\n")
  math(EXPR offset "${offset} + 4000")
endwhile()
file(WRITE "${OUTPUT}.tmp" "// Generated from ${INPUT}; do not edit.\n#include <string_view>\n\nnamespace alpine::codegen {\nextern const std::string_view ${NAME};\nconst std::string_view ${NAME} =\n${pieces};\n} // namespace alpine::codegen\n")
file(COPY_FILE "${OUTPUT}.tmp" "${OUTPUT}" ONLY_IF_DIFFERENT)
