all:
	@:
install:
	install -Dm644 ca-certificates.crt $(DESTDIR)/etc/ssl/certs/ca-certificates.crt
	install -Dm644 LICENSE $(DESTDIR)/usr/share/licenses/ca-certificates/LICENSE
	ln -s certs/ca-certificates.crt $(DESTDIR)/etc/ssl/cert.pem
