/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_QSEE_KEYMASTER_H
#define _UAPI_LINUX_QSEE_KEYMASTER_H

#include <linux/ioctl.h>
#include <linux/types.h>

/*
 * /dev/qsee_keymaster: the commands a phone's PIN and fingerprint providers
 * send to the keymaster64 trusted application, which the bootloader loads.
 * The kernel resolves the application by name and builds each request;
 * nothing else reaches it.
 *
 * Each ioctl returns 0 once keymaster64 has answered, with its own status in
 * @status (0 success, -1 a wrong password, -2 throttled, others its
 * errors), or a negative errno when the command could not be carried.
 * Buffers are user pointers in __u64 fields.
 */
#define QSEE_KM_PASSWORD_MAX	1024
#define QSEE_KM_HANDLE_MAX	4096
#define QSEE_KM_BLOB_MAX	4096
#define QSEE_KM_HAT_SIZE	69

/**
 * struct qsee_km_gk_enroll - Gatekeeper enroll
 * @current_handle: the credential to replace, or 0 for a first enrollment
 * @current_password: its password, or 0 for a first enrollment
 * @desired_password: the new password
 * @handle: receives the new credential's handle
 * @uid: the Gatekeeper user id
 * @current_handle_len: length of @current_handle
 * @current_password_len: length of @current_password
 * @desired_password_len: length of @desired_password
 * @handle_cap: size of @handle
 * @handle_len: set to the new handle's length
 * @status: set to keymaster64's status
 * @reserved: must be zero
 */
struct qsee_km_gk_enroll {
	__u64 current_handle;
	__u64 current_password;
	__u64 desired_password;
	__u64 handle;
	__u32 uid;
	__u32 current_handle_len;
	__u32 current_password_len;
	__u32 desired_password_len;
	__u32 handle_cap;
	__u32 handle_len;
	__s32 status;
	__u32 reserved;
};

/**
 * struct qsee_km_gk_verify - Gatekeeper verify
 * @challenge: the challenge the token is to carry
 * @handle: the credential's handle
 * @password: the password to check
 * @uid: the Gatekeeper user id
 * @handle_len: length of @handle
 * @password_len: length of @password
 * @status: set to keymaster64's status
 * @token: set to the signed authentication token on success
 * @reserved: must be zero
 */
struct qsee_km_gk_verify {
	__u64 challenge;
	__u64 handle;
	__u64 password;
	__u32 uid;
	__u32 handle_len;
	__u32 password_len;
	__s32 status;
	__u8 token[QSEE_KM_HAT_SIZE];
	__u8 reserved[3];
};

/**
 * struct qsee_km_auth_token_key - the wrapped key that checks tokens
 * @blob: receives the key, wrapped for another trusted application
 * @blob_cap: size of @blob
 * @blob_len: set to the key's length
 * @status: set to keymaster64's status
 * @reserved: must be zero
 */
struct qsee_km_auth_token_key {
	__u64 blob;
	__u32 blob_cap;
	__u32 blob_len;
	__s32 status;
	__u32 reserved;
};

#define QSEE_KM_IOCTL_BASE	0xBB
#define QSEE_KM_GK_ENROLL	_IOWR(QSEE_KM_IOCTL_BASE, 0x11, struct qsee_km_gk_enroll)
#define QSEE_KM_GK_VERIFY	_IOWR(QSEE_KM_IOCTL_BASE, 0x12, struct qsee_km_gk_verify)
#define QSEE_KM_AUTH_TOKEN_KEY	_IOWR(QSEE_KM_IOCTL_BASE, 0x13, struct qsee_km_auth_token_key)

#endif /* _UAPI_LINUX_QSEE_KEYMASTER_H */
