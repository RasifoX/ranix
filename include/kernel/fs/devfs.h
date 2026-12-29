/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DEVFS_H
#define DEVFS_H

#include <kernel/vfs.h>

void devfs_register(void);
void devfs_register_device(const char *name, mode_t mode, dev_t rdev, vfs_fops_t *fops);
void devfs_register_device_priv(const char *name, mode_t mode, dev_t rdev, vfs_fops_t *fops, void *priv);
/* The node of a device that can go (one named at the top of /dev) leaves, and
 * comes back as a new one: root's, with the mode given. A path that was looked up
 * before finds nothing in between, and the new node after. */
void devfs_node_can_go(const char *name);   /* said once, after registering it */
void devfs_node_leave(const char *name);
void devfs_node_return(const char *name, mode_t mode);
/* Every node in turn: fn(arg, name, mode, rdev) until it says other than 0 */
int  devfs_each(int (*fn)(void *arg, const char *name, mode_t mode, dev_t rdev), void *arg);
/* Groups that own device nodes, as in the image's /etc/group. A person's
 * session is a member; agent sessions and other users are not. */
#define DEVFS_GID_AUDIO 18
#define DEVFS_GID_DIALOUT 20 /* serial ports: USB serial adapters and boards */
#define DEVFS_GID_INPUT 23
#define DEVFS_GID_VIDEO 27
#define DEVFS_GID_KVM 34     /* /dev/kvm: who may run virtual machines */
#define DEVFS_GID_CLAIM 950  /* /dev/claim: who may hold machine resources */
/* Same as devfs_register_device, with the node owned by root:gid. */
void devfs_register_device_gid(const char *name, mode_t mode, gid_t gid, dev_t rdev, vfs_fops_t *fops);
void devfs_register_device_gid_priv(const char *name, mode_t mode, gid_t gid, dev_t rdev,
                                    vfs_fops_t *fops, void *priv);
/* A node whose hardware is gone: hidden from lookups and listings, kept registered
 * (devfs has no unregister) until the driver shows it again. name as registered. */
void devfs_set_hidden(const char *name, int hidden);
/* a node added at run time (a pty's /dev/pts/N), hidden until shown; never removed */
void *devfs_node_add(const char *name, mode_t mode, dev_t rdev, vfs_fops_t *fops);
void  devfs_node_set_hidden(void *node, int hidden);
/* A node of a device that comes and goes (kernel/device.c); path is copied. Its
 * fops find the device by the inode's rdev: an inode or a mknod copy can outlive
 * the device. devfs_del takes the node away if path still is device rdev. */
void devfs_add(const char *path, mode_t mode, gid_t gid, dev_t rdev, vfs_fops_t *fops);
void devfs_del(const char *path, dev_t rdev);
/* stat of the nodes of a major asks attr for their owner and mode (a pty's
 * slave: whoever opened its master, 0620 group tty, as devpts) */
void devfs_set_major_attr(unsigned major, void (*attr)(dev_t rdev, vfs_stat_t *out));
vfs_fops_t *devfs_fops_for_rdev(dev_t rdev, void **priv_out);
int  devfs_mount(vfs_mount_t *mnt, void *data);
/* kernel/fs/pty.c: the terminal rdev was opened through the devpts instance inst */
int  pty_of_instance(dev_t rdev, const void *inst);

#endif
