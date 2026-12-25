Name:           plexdb
Version:        %{plexdb_version}
Release:        1%{?dist}
Summary:        PlexDB CQL and key-value database server
License:        GPL-3.0
URL:            https://github.com/plexdb/plexdb
BuildArch:      %{plexdb_arch}

# the OTLP plugin is left out: it links to the gRPC of the Ubuntu release it is built on

%description
PlexDB CQL and key-value database server binaries.

%install
rm -rf %{buildroot}
install -Dm755 %{_sourcedir}/plexdb_cql_server        %{buildroot}%{_bindir}/plexdb_cql_server
install -Dm755 %{_sourcedir}/plexdb_keyvalue_server   %{buildroot}%{_bindir}/plexdb_keyvalue_server

%files
%caps(cap_ipc_lock=ep) %attr(0755,root,root) %{_bindir}/plexdb_cql_server
%attr(0755,root,root) %{_bindir}/plexdb_keyvalue_server

%changelog
* Mon Jan 01 2024 PlexDB release automation <noreply@plexdb> - 0-1
- Automated packaging.
