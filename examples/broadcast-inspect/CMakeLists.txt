add_executable(kirino-broadcast-inspect main.c)
set_target_properties(kirino-broadcast-inspect PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF MACOSX_BUNDLE FALSE)
target_link_libraries(kirino-broadcast-inspect PRIVATE kirino_analysis)
target_compile_options(kirino-broadcast-inspect PRIVATE -Wall -Wextra -Werror -Wno-deprecated-declarations)
