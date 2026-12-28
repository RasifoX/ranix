# Windows servers: XAMPP

What was run: the programs of `xampp-portable-windows-x64-8.2.12-0-VS16.zip` as
published, with the DLLs of this directory and `winstart`, under Linux and under
Ranix. Apache 2.4.58 serves files and PHP 8.2.12 pages, MariaDB 10.4.32 keeps a
table over a stop and a start, and a page reads and writes that table through
mysqli and PDO. Apache runs as usual, a parent and a child with its threads, and a
child that dies is replaced; `httpd.exe -X`, one process, works as well.
`tests/xampp.sh` does all of this.

What was not run, or does not work:

- ajp is loaded as XAMPP has it, but there was no Tomcat behind it. https was
  tried with curl and XAMPP's own certificate (TLS 1.3), not with a browser.
- Named events, mutexes and sections are seen by one process only, so
  `httpd.exe -k restart` and `-k shutdown` do not reach a running Apache.
- Between processes: an inherited file has a position of its own in each one
  (Windows shares it); the exit code of a process that was started by another one
  is not known; a mutex left behind is not noticed if the number of the process
  that ended was given to a new one.
- A thread ended with TerminateThread at the moment a completion port woke it
  leaves one packet in the port that nobody gets.
- Nothing can be installed or started as a service: there is no service manager.
- Apache brings its own OpenSSL. No TLS through schannel (secur32), no
  certificate stores (crypt32 has none), no LDAP, no named pipes between a
  server and its clients: use TCP.
- Security descriptors given to CreateFile, CreateDirectory, pipes and
  RegCreateKeyEx are **not applied**: a new file gets the rights that the umask
  leaves, a registry key only those of its owner.
- SetSecurityInfo and SetNamedSecurityInfo turn the list into the mode of the
  file. A deny that a mode cannot say is refused, an allow is left out. Whoever
  may add a file to a directory may also delete and rename in it.
- XAMPP's control panel, FileZilla, Mercury, Tomcat and Perl were not tried.

## Preparation

1. Unpack the zip so that it is `C:\xampp` (`$RXWIN_HOME/xampp`).
2. Copy `vcruntime140.dll`, `vcruntime140_1.dll` and `msvcp140.dll` from
   `mysql\bin` to `apache\bin`, and the first two to `php`. On Windows they come
   with the Visual C++ package.
3. Copy `apache\conf\httpd.conf` to `xa.conf` there, with `Listen
   127.0.0.1:8099`, `ServerName localhost:8099`, and `extra\xa-ssl.conf` in place
   of `extra\httpd-ssl.conf`: a copy with `Listen 127.0.0.1:8443`,
   `<VirtualHost _default_:8443>` and `ServerName localhost:8443`. The rest stays
   as it is.

The database's root has no password in XAMPP. Let it listen on 127.0.0.1 only.
