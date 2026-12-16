idf_component_register(
    SRCS "bed_command.c" "command_parse.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES json
)