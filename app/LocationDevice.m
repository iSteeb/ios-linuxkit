//
//  LocationDevice.m
//  iSH
//
//  Created by Theodore Dubois on 10/20/19.
//
//  termulator does not provide /dev/location. Upstream iSH lets Linux programs
//  read the device's location through it, which links CoreLocation into the
//  app and asks for "Always" authorisation the first time a program opens the
//  device. The published privacy policy says the app never requests location
//  access, and a binary that contains those calls must declare a purpose
//  string (ITMS-90683, reported for build 864) and justify itself to App
//  Review. The device stays registered so that opening it fails with a plain
//  "No such device or address".
//

#include "kernel/fs.h"
#include "fs/dev.h"
#include "kernel/errno.h"

static int location_open(int major, int minor, struct fd *fd) {
    return _ENXIO;
}

const struct dev_ops location_dev = {
    .open = location_open,
};
