#!/bin/bash
#####################################
# Upgrade 146: captive portal for the WiFi tethering AP
#
# Two pieces of this live outside the git checkout and so have to be installed
# rather than just pulled:
#
#  - etc/apache2.site gained an "IncludeOptional .../config/captive-portal.conf"
#    inside the vhost. Apache reads the deployed copy at
#    /etc/apache2/sites-enabled/000-default.conf, so without a recopy fppinit
#    writes a redirect that nothing ever includes and the portal silently does
#    nothing.
#  - etc/systemd/fpp-captive-dns.service is new. Units are copied to
#    /lib/systemd/system at install time, so an upgraded box has no such unit
#    and the wildcard resolver the portal depends on can never start.
#
# Idempotent: both are unconditional copies of the current tree, and the unit
# is only enabled later by fppinit when the setting is actually turned on.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 146: tethering captive portal support"

if [ -f /opt/fpp/etc/systemd/fpp-captive-dns.service ]; then
    cp -f /opt/fpp/etc/systemd/fpp-captive-dns.service /lib/systemd/system/
    systemctl daemon-reload
fi

# Recopy the apache config so the captive-portal include is present.
cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf

# Gracefully reload apache config
gracefullyReloadApacheConf
