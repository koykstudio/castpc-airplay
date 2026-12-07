# Windows-native DNS-SD backend (Cast to PC, 2026-12-07): registers the _airplay._tcp and _raop._tcp services
# through Windows' own mDNS responder (DnsServiceRegister in dnsapi.dll, Windows 10 1809+), so nothing has to be
# installed and nothing else binds UDP 5353.
add_library( dnssd STATIC dnssd_winsd.c )
target_include_directories( dnssd PRIVATE .. )
target_link_libraries( dnssd PUBLIC dnsapi ws2_32 )
