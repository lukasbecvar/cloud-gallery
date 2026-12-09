# Packages the prebuilt static binary tree made by build.sh (rpmbuild -bb, see build.sh).
%global debug_package %{nil}
%global __strip /bin/true
%global _build_id_links none

Name:           cloud-gallery
Version:        %{cg_version}
Release:        1
Summary:        Photo galleries backed up on free image hosts
License:        Unspecified
BuildArch:      x86_64
AutoReqProv:    no
Requires:       glibc >= 2.35
Recommends:     mesa-libGL mesa-libEGL libxkbcommon libwayland-client libX11 dbus-libs

%description
Cloud Gallery keeps every photo on at least two free image hosts (Pixhost, Imgbox,
ImageBam) and stores only the links locally. Images are downloaded back on demand
and verified by SHA-256.

%install
mkdir -p %{buildroot}
cp -a %{cg_root}/. %{buildroot}/

%files
/usr/bin/cloud-gallery
/usr/share/applications/cloud-gallery.desktop
/usr/share/icons/hicolor/*/apps/cloud-gallery.*
/usr/share/doc/cloud-gallery/README.md
/usr/share/licenses/cloud-gallery/LICENSE
