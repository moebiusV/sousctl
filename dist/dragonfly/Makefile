PORTNAME=	sousctl
DISTVERSION=	0.9.0
CATEGORIES=	misc

MAINTAINER=	MAINTAINER_EMAIL
COMMENT=	Command-line controller for Inkbird sous vide cookers
WWW=		https://github.com/moebiusV/sousctl

LICENSE=	ISCL
LICENSE_FILE=	${WRKSRC}/COPYING

LIB_DEPENDS=	libseatuya.so:net/seatuya

GNU_CONFIGURE=	yes
CONFIGURE_ARGS=	--with-seatuya=${LOCALBASE} --docdir=${DOCSDIR}
GNU_CONFIGURE_MANPREFIX=	${PREFIX}/share
INSTALL_TARGET=	install-strip

OPTIONS_DEFINE=	DOCS

.include <bsd.port.mk>
