function(dump_config suffix)
    execute_process(COMMAND "${TOOL}" "--dump_default${suffix}_cfg"
                    OUTPUT_VARIABLE config COMMAND_ERROR_IS_FATAL ANY)
    file(WRITE "${OUTPUT}${suffix}.toml" "${config}")
endfunction()

dump_config("")
if(DUMP_APP_LAUNCHER)
    dump_config("_app")
    dump_config("_launcher")
endif()
