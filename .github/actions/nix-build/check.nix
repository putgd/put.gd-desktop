# Only CI checks have a writable compiler cache mounted in the sandbox.
let
  flake = builtins.getFlake (toString ../../..);
  pkgs = flake.inputs.nixpkgs.legacyPackages.x86_64-linux;
  launcher = "${pkgs.ccache}/bin/ccache";
in
flake.checks.x86_64-linux.putgd.overrideAttrs (old: {
  CMAKE_C_COMPILER_LAUNCHER = launcher;
  CMAKE_CXX_COMPILER_LAUNCHER = launcher;
  CCACHE_DIR = "/tmp/putgd-ccache";
  CCACHE_MAXSIZE = "500M";
  CCACHE_COMPRESSIONLEVEL = "6";
  preBuild = ''
    # The compiler wrapper also takes flags from the Nix environment.
    export CCACHE_NAMESPACE=$(printf '%s\n' "$CXX" "$NIX_CFLAGS_COMPILE" | sha256sum | cut -d' ' -f1)
    ${launcher} --zero-stats
    started=$(date +%s)
  '';
  postBuild = ''
    ${launcher} --show-stats
    ${launcher} --evict-older-than "$(( $(date +%s) - started + 60 ))s"
  '';
})
