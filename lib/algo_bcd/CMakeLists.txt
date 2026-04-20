# algo_bcd is compiled as a unity build included from provider.c.
# No sources are registered here to prevent double-compilation of the
# inner .c files that bcd.c pulls in via #include.
idf_component_register()
