LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "git://github.com/Bojorge/assignment-6-bojorge.git;protocol=https;branch=main"
PV = "1.0+git${SRCPV}"
SRCREV = "50573fe6577b704284934f60877265800f27a5cb"

#S = "${WORKDIR}/git"

TARGET_LDFLAGS += "-pthread -lrt"

inherit update-rc.d

INITSCRIPT_NAME = "S99aesdsocket"
INITSCRIPT_PARAMS = "defaults 99"

do_configure() {
    :
}

do_compile() {
    oe_runmake -C ${S}/server
}

do_install() {
    install -d ${D}${bindir}
    install -m 0755 ${S}/server/aesdsocket ${D}${bindir}/aesdsocket

    install -d ${D}${sysconfdir}/init.d
    install -m 0755 ${S}/server/aesdsocket-start-stop ${D}${sysconfdir}/init.d/S99aesdsocket
}

