# $NetBSD$
#
# The Aalbus initramfs generator: mksh + mdevd + irtool, used instead of
# dracut (which would bring bash into the base system).
#
# The source lives in this repository (src/initramfs), not in a tarball.
# Point AALBUS_SRCDIR elsewhere if this pkgsrc tree is used on its own.

DISTNAME=	aalbus-initramfs-0.1
CATEGORIES=	sysutils
MASTER_SITES=	# none
DISTFILES=	# none

MAINTAINER=	staal1978@gmail.com
HOMEPAGE=	https://github.com/Aalbus-linux/Aalbus
COMMENT=	Small initramfs generator built on mksh and mdevd
# The repository's licence. Not yet in pkgsrc/licenses: add it there.
LICENSE=	poetic-license

AALBUS_SRCDIR?=	${.CURDIR}/../../../../../src/initramfs

WRKSRC=		${WRKDIR}/initramfs
NO_CONFIGURE=	yes
MAKE_FLAGS+=	PREFIX=${PREFIX}
MAKE_FLAGS+=	DATADIR=${PREFIX}/share/aalbus-initramfs
MAKE_FLAGS+=	CC=${CC:Q} CFLAGS=${CFLAGS:Q}

# irtool includes <linux/loop.h>
BUILD_DEPENDS+=	musl-kernel-headers-[0-9]*:../../Aalbus/musl-kernel-headers

# Copied into every initramfs, so they must be there at run time.
DEPENDS+=	mksh-[0-9]*:../../Aalbus/mksh
# mdevd -C (coldplug when ready) appeared in 0.1.3.0. Tested with 0.1.8.2.
DEPENDS+=	mdevd>=0.1.3:../../Aalbus/mdevd

do-extract:
	${MKDIR} ${WRKSRC}
	${CP} -R ${AALBUS_SRCDIR}/. ${WRKSRC}/

.include "../../mk/bsd.pkg.mk"
