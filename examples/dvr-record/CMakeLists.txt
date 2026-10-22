add_executable(kirino-dvr-record main.c)
set_target_properties(kirino-dvr-record PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF MACOSX_BUNDLE FALSE)
target_link_libraries(kirino-dvr-record PRIVATE kirino_analysis)
target_compile_options(kirino-dvr-record PRIVATE -Wall -Wextra -Werror)
