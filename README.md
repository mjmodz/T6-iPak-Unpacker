# Black Ops II iPak Unpacker

`iPak_Unpacker.exe` extracts image assets from supported *Call of Duty: Black Ops II* `.ipak` archives.

## Supported Formats

- Retail PC
- Retail Xbox 360
- GreenLight

The archive format is detected automatically. Manual overrides are available for unusual files.

## Usage

Keep the executable and `iPak_Utils` folder together:

```text
iPak_Unpacker.exe
iPak_Utils\
```

Drag one or more `.ipak` files onto `iPak_Unpacker.exe`, or run:

```text
iPak_Unpacker.exe file.ipak [more.ipak ...]
```

Extracted DDS files are written to:

```text
exported_files\<archive name>\
```

## Options

```text
--pc            Force the retail PC parser
--xbox          Force the retail Xbox 360 parser
--greenlight    Force the GreenLight parser
--verify-only   Verify a retail PC archive without writing DDS files
--no-overwrite  Keep existing output files
--help          Show command-line help
```

## Texture Handling

- Retail PC image names are restored from the databases in `iPak_Utils`.
- Retail Xbox and GreenLight names are read from archive metadata.
- `_n` and `_nml` normal maps are exported as previewable DXT5 DDS files.
- GreenLight exports include `manifest.csv` with detected dimensions, format, mip count, and confidence.
- Supported GreenLight layouts include streamed mip chunks and multi-mip chunks followed by packed mip tails.

## Project Structure

```text
src\
├── app\
│   └── main.cpp
├── formats\
│   ├── pc_ipak.cpp
│   ├── pc_ipak.hpp
│   ├── xbox_ipak.cpp
│   ├── xbox_ipak.hpp
│   ├── greenlight_ipak.cpp
│   └── greenlight_ipak.hpp
└── names\
    ├── image_names.cpp
    └── image_names.hpp

iPak_Utils\
├── image_names.csv
└── *.tilk

resources\
└── app.ico

third_party\
└── minilzo\
```

## Building

Run:

```text
build_windows.bat
```

CMake is not required. The builder supports:

- Visual Studio 2022 Build Tools with Desktop development with C++
- MinGW-w64 with C++20 support

A successful build creates:

```text
dist\
├── iPak_Unpacker.exe
├── README.md
├── LICENSE
└── iPak_Utils\
```

Temporary compiler files are removed after a successful build. Failed builds keep `build\build.log` for troubleshooting.
