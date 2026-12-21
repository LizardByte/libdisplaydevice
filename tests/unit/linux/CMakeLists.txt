if(TARGET PkgConfig::DD_SYSTEMD)
    add_dd_test_dir(ADDITIONAL_LIBRARIES PkgConfig::DD_SYSTEMD Boost::scope)
endif()
