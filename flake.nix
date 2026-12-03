{
  description = "Omni Duplex Runtime development environment (C++20 + TLA+/TLC)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { nixpkgs, ... }:
    let
      systems = [
        "aarch64-darwin"
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems =
        f:
        nixpkgs.lib.genAttrs systems (
          system:
          let
            pkgs = import nixpkgs { inherit system; };
          in
          f system pkgs
        );
    in
    {
      devShells = forAllSystems (
        _system: pkgs:
        let
          # On macOS, keep Apple Clang and the Xcode SDK for Metal/CoreML/CoreAudio.
          mkShell = if pkgs.stdenv.hostPlatform.isDarwin then pkgs.mkShellNoCC else pkgs.mkShell;
          tla2toolsJar = pkgs.fetchurl {
            url = "https://github.com/tlaplus/tlaplus/releases/download/v1.7.4/tla2tools.jar";
            hash = "sha256-k2omIGHJFGlN/WaaVDviRXPEXVqg/yCouWsj0B4FDog=";
          };
        in
        {
          default = mkShell {
            name = "omni-duplex-dev";
            packages = with pkgs; [
              cmake
              ninja
              gnumake
              pkg-config
              clang-tools
              python3
              jdk21_headless
            ];
            TLA2TOOLS_JAR = "${tla2toolsJar}";
          };
        }
      );

      formatter = forAllSystems (_system: pkgs: pkgs.nixfmt);
    };
}
