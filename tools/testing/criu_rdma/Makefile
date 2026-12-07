# SPDX-License-Identifier: GPL-2.0
#
# Out-of-band validators for mlx5 vfmig. Build with:
#   make -C tools/testing/criu_rdma
#   make -C tools/testing/criu_rdma probes	# also the libibverbs probes

CC	?= gcc
CFLAGS	?= -O2 -g
CFLAGS	+= -Wall -Wextra

UAPI	:= ../../../include/uapi/linux/mlx5_vfmig.h

PROGS	:= tools/mlx5_vfmig probes/vfmig_fence
VERBS_PROGS := probes/rc_pair probes/umr_release_probe probes/q_counter_room \
	       probes/cq_arm_holder probes/event_files_probe probes/cq_early_holder \
	       probes/qp_sq_state_probe probes/srq_state_probe \
	       probes/srq_restore_probe probes/srq_restore_vf_holder \
	       probes/srq_qp_restore_probe probes/srq_qp_restore_vf_holder \
	       probes/srq_netlink_probe probes/rxe_mid_message_probe

all: $(PROGS)

probes: $(PROGS) $(VERBS_PROGS)

tools/mlx5_vfmig: tools/mlx5_vfmig.c $(UAPI)
	$(CC) $(CFLAGS) -o $@ $<

probes/vfmig_fence: probes/vfmig_fence.c $(UAPI)
	$(CC) $(CFLAGS) -o $@ $<

probes/rc_pair: probes/rc_pair.c
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/umr_release_probe: probes/umr_release_probe.c $(UAPI)
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/q_counter_room: probes/q_counter_room.c
	$(CC) $(CFLAGS) -o $@ $< -lmlx5 -libverbs

probes/cq_arm_holder: probes/cq_arm_holder.c
	$(CC) $(CFLAGS) -o $@ $< -lmlx5 -libverbs

probes/event_files_probe: probes/event_files_probe.c \
			  ../../../include/uapi/rdma/ib_user_ioctl_cmds.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/cq_early_holder: probes/cq_early_holder.c
	$(CC) $(CFLAGS) -o $@ $< -lmlx5 -libverbs

probes/qp_sq_state_probe: probes/qp_sq_state_probe.c \
			  ../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h \
			  ../../../include/uapi/rdma/mlx5-abi.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/srq_state_probe: probes/srq_state_probe.c \
			../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h \
			../../../include/uapi/rdma/mlx5-abi.h \
			../../../include/uapi/rdma/rxe_user_ioctl_cmds.h \
			../../../include/uapi/rdma/rdma_user_rxe.h
	$(CC) $(CFLAGS) -o $@ $< -lmlx5 -libverbs

probes/srq_restore_probe: probes/srq_restore_probe.c \
			  ../../../include/uapi/rdma/ib_user_ioctl_cmds.h \
			  ../../../include/uapi/rdma/rxe_user_ioctl_cmds.h \
			  ../../../include/uapi/rdma/rdma_user_rxe.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/srq_qp_restore_probe: probes/srq_qp_restore_probe.c \
			     ../../../include/uapi/rdma/ib_user_ioctl_cmds.h \
			     ../../../include/uapi/rdma/rxe_user_ioctl_cmds.h \
			     ../../../include/uapi/rdma/rdma_user_rxe.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/srq_netlink_probe: probes/srq_netlink_probe.c \
			  ../../../include/uapi/rdma/rdma_netlink.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/rxe_mid_message_probe: probes/rxe_mid_message_probe.c \
			      ../../../include/uapi/rdma/ib_user_ioctl_cmds.h \
			      ../../../include/uapi/rdma/rxe_user_ioctl_cmds.h \
			      ../../../include/uapi/rdma/rdma_user_rxe.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/srq_qp_restore_vf_holder: probes/srq_qp_restore_vf_holder.c \
				 ../../../include/uapi/rdma/ib_user_ioctl_cmds.h \
				 ../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h \
				 ../../../include/uapi/rdma/mlx5-abi.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

probes/srq_restore_vf_holder: probes/srq_restore_vf_holder.c \
			      ../../../include/uapi/rdma/ib_user_ioctl_cmds.h \
			      ../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h \
			      ../../../include/uapi/rdma/mlx5-abi.h
	$(CC) $(CFLAGS) -o $@ $< -libverbs

clean:
	rm -f $(PROGS) $(VERBS_PROGS)

.PHONY: all probes clean
