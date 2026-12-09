{
  description = "Build environment for the diskOS Disco! mq_ui on Apple silicon: Apple container and Disco's published MIPS toolchain";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";

  outputs =
    { nixpkgs, ... }:
    let
      system = "aarch64-darwin";
      pkgs = nixpkgs.legacyPackages.${system};
      container = pkgs.container;
      image = "disco-mq-ui-builder";

      # Disco's published compiler (GCC 11.2.0, musl 1.2.6; MIPS32r2, FP64, NaN2008), Linux x86_64.
      # Kept packed: it is unpacked inside the Linux image, never on the Mac.
      toolchain = pkgs.fetchurl {
        url = "https://github.com/zmd22/diskos-disco/releases/download/toolchain-gcc11.2/mipsel-n2008-musl-cross-gcc11.2.0-musl1.2.6-linux-x86_64.tar.xz";
        sha256 = "20a212c029f6da26c7545c5c96547cfa92a68d0df408a4943abbcc35a3ac49c6";
      };

      script =
        name: text:
        pkgs.writeShellApplication {
          inherit name text;
          runtimeInputs = [ container ];
        };

      app = drv: {
        type = "app";
        program = pkgs.lib.getExe drv;
      };

      # Start Apple's container services (they stop again with `nix run .#stop`).
      start = script "disco-build-start" ''
        container system start --enable-kernel-install
      '';

      stop = script "disco-build-stop" ''
        container system stop
      '';

      # Build the Linux image: the Containerfile plus the compiler archive.
      mkImage = script "disco-build-image" ''
        ctx=$(mktemp -d)
        trap 'rm -rf "$ctx"' EXIT
        cp ${./Containerfile} "$ctx/Containerfile"
        cp ${toolchain} "$ctx/toolchain.tar.xz"
        container build --arch amd64 -t ${image} -f "$ctx/Containerfile" "$ctx"
      '';

      # Build mq_ui with Disco's own wrapper, ui/tools/build_device.py (docs/DEV_WORKFLOW.md).
      #   nix run .#build -- <disco source root> <output root> <candidate name> [jobs]
      # Objects are kept in <output root>/mips-cache; the binaries land in <output root>/<candidate name>.
      # Starts the container services and builds the image first when they are not there yet.
      build = script "disco-build" ''
        container system status >/dev/null 2>&1 || ${pkgs.lib.getExe start}
        container image inspect ${image} >/dev/null 2>&1 || ${pkgs.lib.getExe mkImage}
        src=$(cd "$1" && pwd)
        mkdir -p "$2"
        out=$(cd "$2" && pwd)
        name=$3
        jobs=''${4:-8}
        container run --rm --arch amd64 -c "$jobs" -m 8g -u "$(id -u):$(id -g)" \
          -v "$src:/src" -v "$out:/out" ${image} \
          python3 /src/ui/tools/build_device.py \
            --toolchain /opt/mipsel-n2008-musl-cross \
            --cache /out/mips-cache --out "/out/$name" --jobs "$jobs"
      '';
    in
    {
      packages.${system} = {
        inherit container toolchain;
      };
      apps.${system} = {
        start = app start;
        stop = app stop;
        image = app mkImage;
        build = app build;
      };
    };
}
