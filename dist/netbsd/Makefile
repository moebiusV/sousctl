# $NetBSD$

DISTNAME=	sousctl-0.9.0
CATEGORIES=	misc
MASTER_SITES=	${MASTER_SITE_GITHUB:=moebiusV/}

MAINTAINER=	MAINTAINER_EMAIL
HOMEPAGE=	https://github.com/moebiusV/sousctl
COMMENT=	Command-line controller for Inkbird sous vide cookers
LICENSE=	isc

USE_LANGUAGES=	c
GNU_CONFIGURE=	yes
CONFIGURE_ARGS+=	--with-seatuya=${BUILDLINK_PREFIX.seatuya}

.include "../../net/seatuya/buildlink3.mk"
.include "../../mk/bsd.pkg.mk"
