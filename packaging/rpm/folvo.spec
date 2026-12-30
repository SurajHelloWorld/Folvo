Name:           folvo
Version:        0.1.0
Release:        6.1%{?dist}
Summary:        Ultra-fast, clean, minimal PDF reader powered by Folvo Core (libfolvo)

License:        AGPL-3.0-or-later
URL:            https://github.com/SurajHelloWorld/folvo
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  cmake >= 3.16
BuildRequires:  ninja-build
BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  pkgconfig
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  mupdf-devel
BuildRequires:  tesseract-devel
BuildRequires:  harfbuzz-devel
BuildRequires:  openjpeg2-devel
BuildRequires:  jbig2dec-devel
BuildRequires:  libjpeg-turbo-devel
BuildRequires:  gumbo-parser-devel
BuildRequires:  mujs-devel
BuildRequires:  zlib-devel

Requires:       qt6-qtbase
Requires:       qt6-qtdeclarative
Requires:       tesseract-langpack-eng

%description
Folvo is a fast, clean, minimal PDF reader for Linux powered by Folvo Core
(libfolvo), a UI-agnostic C11 tiled rendering and PDF engine built on MuPDF
with lazy offline Tesseract OCR. The desktop frontend (folvo-qt) uses a native
GPU-accelerated Qt 6 Quick Scene Graph viewport supporting Vulkan, OpenGL, and
software fallback.

%prep
%autosetup

%build
cmake -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DFOLVO_BUILD_QT=ON \
    -DFOLVO_BUILD_GTK=OFF
cmake --build build -j"$(nproc)"

%install
install -Dm755 build/folvo-qt %{buildroot}%{_bindir}/folvo-qt
install -Dm755 build/folvo %{buildroot}%{_bindir}/folvo
install -Dm644 folvo.desktop %{buildroot}%{_datadir}/applications/folvo.desktop

%files
%license README.md
%doc README.md ARCHITECTURE.md
%{_bindir}/folvo-qt
%{_bindir}/folvo
%{_datadir}/applications/folvo.desktop

%changelog
* Wed Dec 30 2026 Folvo Contributors <folvo@users.noreply.github.com> - 0.1.0-1
- Initial Fedora RPM package with GPU-accelerated Qt 6 Quick frontend (folvo-qt) and folvo CLI
