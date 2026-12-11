Name:           sousctl
Version:        0.9.0
Release:        1%{?dist}
Summary:        Command-line controller for Inkbird sous vide cookers

License:        ISC
URL:            https://github.com/moebiusV/sousctl
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  seatuya-devel >= 0.2.0

%description
sousctl runs an Inkbird sous vide cooker from the command line, over
the local network with no cloud: ramps, holds and pauses chained SoX-style,
every target read back from the cooker, the cooker powered off when the
chain ends or is stopped.  It talks to the cooker through libseatuya.

%prep
%setup -q

%build
%configure
%make_build

%install
%make_install

%check
%make_build check

%files
%license COPYING
%{_bindir}/sousctl
%{_mandir}/man1/sousctl.1*
%{_docdir}/%{name}/

%changelog
# Packager: add your changelog entries below in standard RPM format.
# * Fri Dec 11 2026 Your Name <your@email.com> - 0.9.0-1
# - Initial package
