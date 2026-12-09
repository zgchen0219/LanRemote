file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/lanremote-signal.service" unit)
foreach(setting
    "DynamicUser=yes" "LoadCredential=signal.psk:/etc/lanremote/signal.psk"
    "RuntimeDirectory=lanremote-signal" "RuntimeDirectoryMode=0700"
    "ExecStartPre=/usr/bin/install -m 0600 %d/signal.psk %t/lanremote-signal/signal.psk"
    "ExecStart=/usr/local/bin/lanremote-signal --psk-file %t/lanremote-signal/signal.psk --allow-v4-only --relay-kbps 24000 --relay-max-sessions 4"
    "MemoryHigh=16M" "MemoryMax=24M" "MemorySwapMax=0"
    "CPUQuota=30%" "CPUWeight=10" "Nice=19" "IOSchedulingClass=idle" "TasksMax=4"
    "NoNewPrivileges=yes" "ProtectSystem=strict" "ProtectHome=yes" "CapabilityBoundingSet=")
    string(REGEX REPLACE "=.*$" "" key "${setting}")
    set(entries ${unit})
    list(FILTER entries INCLUDE REGEX "^${key}=")
    if(NOT entries STREQUAL setting)
        message(FATAL_ERROR "Unexpected systemd service setting for ${key}")
    endif()
endforeach()
