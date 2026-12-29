# lua for norns

[lua 5.3.6](https://www.lua.org) (license: see the end of `lua.h`), built into norns instead of using the shared library of the system. same language, same standard library, same search paths as the debian package.

changes to the original:
- `%`, `//` and integer to float conversion use 32 bit instructions when the values fit
- table access, `==`, `<` and `<=` have a short path for the common types
- integers and whole floats are converted to strings without `printf`
- small objects come from a memory pool
