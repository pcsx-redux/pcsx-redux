{
  stdenv,
  lib,
  fetchFromGitHub,
  libuv,
  zlib,
  curl,
  ffmpeg,
  sdl3,
  capstone,
  freetype,
  libX11,
  pkg-config,
  imagemagick,
  luajitPackages,
  multipart-parser-c,
  fmt,
  magic-enum,
  gtest,
  tl-expected,
  elfio,
  tracy,
  md4c,
  uriparser,
  ucl,
  llhttp,
  zip,
  libxcb,
  libGL,

  src,
  debugBuild ? false,
  platforms,
  gccMips,
  withOpenbios ? true,
}:
let
  # TODO: read the revs from elsewhere to avoid duplication
  submodules = [
    ({
      owner = "grumpycoders";
      repo = "zep";
      rev = "56b02d059b5e26c672d212d61e2e1e65469480e2";
      hash = "sha256-iQcFyfBuPok0aLmeFhez6kue5Yx2xsKwDfMX8HQ00BE=";
    })
    ({
      owner = "pcsx-redux";
      repo = "thorvg";
      rev = "1f40abd125c7b9965f2742cd29115fc832d521df";
      hash = "sha256-y83zaLQzbMSmksgdwRC7DDIiiFc9VFTSBHmI0XvS7Q0=";
    })
    ({
      owner = "grumpycoders";
      repo = "imgui_md";
      rev = "193314702e08c9e338a0b9d9346cb93ed4d8b758";
      hash = "sha256-U783p+I1Sy0Dpmz5wRRp6qLiNqcIZ7pUb3Zezgmwhxc=";
    })
    ({
      owner = "herumi";
      repo = "xbyak";
      rev = "6207534cb62880c54ce9f6d480ff6d22a9a7b31b";
      hash = "sha256-GwsHEjqUBExb4pIZ6Z6YWGka0Fx3Qby4YYG0Otm6OAw=";
    })
    ({
      owner = "lunarmodules";
      repo = "luafilesystem";
      rev = "7f89bc0c6529497e0bc45b33467bf6cbcf6e989d";
      hash = "sha256-vSP+KFxSzpzG+nJp0+YF+cDo0eddV3PvAm/jyzFDp14=";
    })
    ({
      owner = "grumpycoders";
      repo = "luajit";
      rev = "07c36331bb4e1140322a6f8d91d53b9c2767ed46";
      hash = "sha256-UNoib5Kf3NxkIKaerZW9NrQ3lyQn0WXvBFRQT+KJrYs=";
    })
    ({
      owner = "ocornut";
      repo = "imgui";
      rev = "b48d1afbe8ee8b238e2961dc363a949dd7304e23";
      hash = "sha256-PknWLxYuXQ73TCFN+eKOJDNLGbg/ZqKSF6mFxkJG6vI=";
    })
    ({
      owner = "epezent";
      repo = "implot";
      rev = "d3a974d62bbe414135c8f29882c21f494684b1bf";
      hash = "sha256-d0jyQDASB2HJ7eWEHkm1hMg8o/yUIeQQRxPiCFwtS3w=";
    })
    ({
      owner = "taocpp";
      repo = "PEGTL";
      rev = "d7b821b1e5ed6ab321625f50427c4ae0b78909d5";
      hash = "sha256-1hTwoTCkfOX7e0unAlZ8TnYva3enkCgfrfriZfx2AoE=";
    })
    ({
      owner = "nothings";
      repo = "stb";
      rev = "ae721c50eaf761660b4f90cc590453cdb0c2acd0";
      hash = "sha256-BIhbhXV7q5vodJ3N14vN9mEVwqrP6z9zqEEQrfLPzvI=";
    })
    ({
      owner = "pcsx-redux";
      repo = "iec-60908b";
      rev = "158cf36c4305b454681cb3b91a0d19d3ffee3071";
      hash = "sha256-Bs+vYAHNNYH+VB5M4BrbSwU/UCc1BfPkWyEb49DphGw=";
    })
    ({
      owner = "rixnobis";
      repo = "cueparser";
      rev = "9eacf51e56ff98dc5c9f53fbe55869abbddf156c";
      hash = "sha256-Ek4gXKwuMFfDt5prrDLYD0pHMaiRMYyiyXurg2H0g6c=";
    })
    ({
      owner = "ArthurSonzogni";
      repo = "FTXUI";
      rev = "f921fad208912747c17d129a8ef75ec7624b6eec"; # v7.0.3
      hash = "sha256-hKdmzraAgKwvOGQXpglD9lm0465j92AAn2MhS9ZM4jA=";
      dest = "third_party/ftxui";
    })
    # The core includes the guest-side ABI headers, so this is needed even
    # when openbios itself is not built.
    ({
      owner = "pcsx-redux";
      repo = "nugget";
      rev = "3a906d5fbaae3eececd264b171ce585930e2a5ef";
      hash = "sha256-6v1JKsvhwS8F7i8IyYyNgIV7uuJEcTwVFYsOzrd6QOA=";
      dest = "src/mips";
    })
    ({
      owner = "Taywee";
      repo = "args";
      rev = "35414206ed9b8aa838a4a0b4c9194604c564d5ac";
      hash = "sha256-bBW4ElztuMgtgeYF3VfEBA1Lgn+c2LYyjPFAMqDJWWw=";
    })
    ({
      owner = "pcsx-redux";
      repo = "pocketstation";
      rev = "a521a555a11b1122dbbf543b9e21e3dce2e122e2";
      hash = "sha256-CCOIf+nrS0CYEYvvE5sqgLpMJjJMZHUTDvrIGxo91OU=";
      dest = "src/pocketstation";
    })
  ] ++ lib.optional stdenv.hostPlatform.isAarch {
    owner = "grumpycoders";
    repo = "vixl";
    rev = "53ad192b26ddf6edd228a24ae1cffc363b442c01";
    hash = "sha256-p9Z2lFzhqnHnFWfqT6BIJBVw2ZpkVIxykhG3jUHXA84=";
  };

  fetchSubmodule = { owner, repo, rev, hash, dest ? "third_party/${repo}" }@args:
      "cp -ruT --no-preserve=all ${(fetchFromGitHub (removeAttrs args [ "dest" ])).out} ${dest}";

in stdenv.mkDerivation {
  pname = "pcsx-redux";
  version = "0.99test";
  inherit src;

  preConfigure = ''
    cp -ruT --no-preserve=all ${tracy.src} third_party/tracy
  '' + builtins.concatStringsSep "\n" (map fetchSubmodule submodules);

  nativeBuildInputs = [
    pkg-config
    imagemagick
  ] ++ lib.optionals withOpenbios [
    # unwrap them
    gccMips.cc
    gccMips.bintools.bintools
    zip
  ];

  buildInputs = [
    ucl
    md4c
    luajitPackages.libluv
    multipart-parser-c
    fmt
    magic-enum
    gtest
    tl-expected
    elfio
    libuv
    tracy
    curl.dev
    zlib
    ffmpeg.dev
    sdl3
    capstone
    freetype.dev
    uriparser
    libX11
    libxcb
    libGL
    llhttp
  ];

  makeFlags = [
    (lib.optionalString withOpenbios "openbios")
    "pcsx-redux"
    "PREFIX=mipsel-unknown-none-elf"
  ];

  installFlags = [
    "install"
    (lib.optionalString withOpenbios "install-openbios")
    "DESTDIR=$(out)"
  ];

  # TODO: learn how to use separate debug info
  dontStrip = debugBuild;
  enableDebugging = debugBuild;

  enableParallelBuilding = true;

  meta = {
    homepage = "https://pcsx-redux.consoledev.net";
    description = "PlayStation 1 emulator and debugger";
    mainProgram = "pcsx-redux";
    inherit platforms;
  };
}
