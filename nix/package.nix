# Kernel modules + firmware for the X1 Carbon Gen 13 cameras, built with the repository Makefile.
#   boot.extraModulePackages = [ (config.boot.kernelPackages.callPackage ./nix/package.nix {}) ];
#   hardware.firmware        = [ (config.boot.kernelPackages.callPackage ./nix/package.nix {}) ];
{
  lib,
  stdenv,
  kernel,
}:
assert lib.assertMsg (lib.versions.majorMinor kernel.version == "6.18") ''
  x1c13-ir-camera: drivers based on Linux 6.18, the kernel is ${kernel.version}
  (see README, "Kernel versions"), or set boot.kernelPackages = pkgs.linuxPackages_6_18.'';
  stdenv.mkDerivation {
    pname = "x1c13-ir-camera";
    inherit (kernel) version;
    src = lib.cleanSource ../.;
    nativeBuildInputs = kernel.moduleBuildDependencies;
    makeFlags =
      kernel.commonMakeFlags
      ++ [
        "KVER=${kernel.modDirVersion}"
        "KDIR=${kernel.dev}/lib/modules/${kernel.modDirVersion}/build"
      ];
    installPhase = ''
      runHook preInstall
      make $makeFlags install \
        MODDIR=$out/lib/modules/${kernel.modDirVersion}/updates \
        FWDIR=$out/lib/firmware DEPMOD=true
      runHook postInstall
    '';
    meta = {
      description = "Colour + IR camera of the ThinkPad X1 Carbon Gen 13 behind the Intel CVS";
      license = lib.licenses.gpl2Only;
      platforms = ["x86_64-linux"];
    };
  }
