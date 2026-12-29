# lua for norns

[lua 5.3.6](https://www.lua.org) (license: see the end of `lua.h`), built into norns instead of using the shared library of the system. same language, same standard library, same search paths as the debian package.

changes to the original:
- `%`, `//` and integer to float conversion use 32 bit instructions when the values fit
- `lvm.c`: the main loop keeps its state in registers and jumps directly from one instruction to the next. rare cases of arithmetic, `for` and bit operations are moved out of it. hooks cost nothing while they are not used
- calls and returns of lua functions, library functions, `pairs` and `ipairs` are done inside the main loop
- `table.insert` and `table.remove` move the elements of plain tables directly
- table access, `==`, `<` and `<=` have a short path for the common types
- integers and whole floats are converted to strings without `printf`
- small objects come from a memory pool
