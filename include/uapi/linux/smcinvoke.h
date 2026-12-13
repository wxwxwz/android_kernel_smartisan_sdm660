#ifndef _UAPI_SMCINVOKE_H_
#define _UAPI_SMCINVOKE_H_


#include <linux/types.h>
#include <linux/ioctl.h>

#define SMCINVOKE_USERSPACE_OBJ_NULL	-1

struct smcinvoke_buf {
	__u64	addr;
	__u64	size;
};

struct smcinvoke_obj {
	__s64		fd;
	__s64		reserved;
};

union smcinvoke_arg {
	struct smcinvoke_buf	b;
	struct smcinvoke_obj	o;
};

/*
 * struct smcinvoke_cmd_req: This structure is transparently sent to TEE
 * @op - Operation to be performed
 * @counts - number of aruments passed
 * @result - result of invoke operation
 * @argsize - size of each of arguments
 * @args - args is pointer to buffer having all arguments
 */
struct smcinvoke_cmd_req {
	__u32	op;
	__u32	counts;
	__s32		result;
	__u32	argsize;
	__u64 args;
};

#define SMCINVOKE_IOC_MAGIC    0x98

#define SMCINVOKE_IOCTL_INVOKE_REQ \
	_IOWR(SMCINVOKE_IOC_MAGIC, 1, struct smcinvoke_cmd_req)

#endif /* _UAPI_SMCINVOKE_H_ */
