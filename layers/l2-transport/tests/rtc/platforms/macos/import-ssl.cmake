# The exported upstream static LibDataChannel package references OpenSSL
# imported targets, but it does not call find_dependency(OpenSSL).
find_package(OpenSSL REQUIRED)
