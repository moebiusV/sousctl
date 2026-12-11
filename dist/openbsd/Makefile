COMMENT =	command-line controller for Inkbird sous vide cookers

DISTNAME =	sousctl-0.9.0

CATEGORIES =	misc

HOMEPAGE =	https://github.com/moebiusV/sousctl

MAINTAINER =	MAINTAINER_EMAIL

# ISC
PERMIT_PACKAGE =	Yes

WANTLIB +=	c m seatuya

LIB_DEPENDS =	net/seatuya

CONFIGURE_STYLE =	gnu
CONFIGURE_ARGS +=	--with-seatuya=${LOCALBASE}

.include <bsd.port.mk>
