# Инструкция по сборке для агента

Рабочая сборка должна повторять профиль CLion `RP2040`.

## Configure

```powershell
$env:PICO_SDK_PATH = 'F:/pico-sdk'
$env:PICOTOOL_FETCH_FROM_GIT_PATH = 'c:\temp\'
$env:PATH = 'C:\Users\xr1p\AppData\Local\Programs\CLion\bin\mingw\bin;' + $env:PATH

& 'C:\Users\xr1p\AppData\Local\Programs\CLion\bin\cmake\win\x64\bin\cmake.exe' `
  -DCMAKE_BUILD_TYPE=RelWithDebInfo `
  -DCMAKE_MAKE_PROGRAM=C:/Users/xr1p/AppData/Local/Programs/CLion/bin/ninja/win/x64/ninja.exe `
  -DPICO_PLATFORM=rp2040 `
  -G Ninja `
  -S C:\Users\xr1p\CLionProjects\sound2lpt `
  -B C:\Users\xr1p\CLionProjects\sound2lpt\cmake-build-rp2040
```

## Build

```powershell
.\build.ps1
```

Equivalent expanded command:

```powershell
$env:PICO_SDK_PATH='F:/pico-sdk'; $env:PICOTOOL_FETCH_FROM_GIT_PATH='c:\temp\'; $env:PATH='C:\Users\xr1p\AppData\Local\Programs\CLion\bin\mingw\bin;' + $env:PATH; & 'C:\Users\xr1p\AppData\Local\Programs\CLion\bin\cmake\win\x64\bin\cmake.exe' --build C:\Users\xr1p\CLionProjects\sound2lpt\cmake-build-rp2040 --target sound2lpt -j 14
```

## Notes

- `PICOTOOL_FETCH_FROM_GIT_PATH` должен указывать на `c:\temp\`; там лежит/кэшируется `picotool`.
- `C:\Users\xr1p\AppData\Local\Programs\CLion\bin\mingw\bin` должен быть в `PATH`, иначе `C:\Temp\picotool\picotool.exe` падает с `0xc0000135` из-за отсутствующих MinGW runtime DLL.
- Не использовать случайный системный CMake/Ninja для основной проверки, если задача про сборку проекта. Использовать CLion CMake/Ninja из команд выше.
- `bin/`, `cmake-build-rp2040/` и agent build directories являются артефактами сборки и не коммитятся.
