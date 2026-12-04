
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2019-2020 Intel Corporation

if not is_linux or not dpdk_conf.has('RTE_ARCH_X86_64')
        build = false
        reason = 'only supported on x86_64 Linux'
        subdir_done()
endif

if dpdk_conf.get('RTE_IOVA_IN_MBUF') == 0
    subdir_done()
endif

sources = files(
        'dlb2.c',
        'dlb2_iface.c',
        'dlb2_xstats.c',
        'pf/dlb2_main.c',
        'pf/dlb2_pf.c',
        'pf/base/dlb2_resource.c',
        'rte_pmd_dlb2.c',
        'dlb2_selftest.c',
)

if host_machine.system() == 'linux'
	sources += files('bifurcated/dlb2_vdev.c')
endif

headers = files('dlb2_frag.h', 'rte_pmd_dlb2.h')

deps += ['mbuf', 'mempool', 'ring', 'pci', 'bus_pci', 'bus_vdev']

dlb_pmd_opts = ['bypass_fence', 'hw_credits_checks', 'sw_credits_checks', 'type_check']
dlb_pmd_defines = ['DLB2_BYPASS_FENCE_ON_PP', 'DLB_HW_CREDITS_CHECKS', 'DLB_SW_CREDITS_CHECKS', 'DLB_TYPE_CHECK']
dlb_pmd_default = ['0','0','1','1']
dlb_pmd_args = []

#DLB PMD arguments can be provided as -Ddlb_pmd_args=option1:value1,option2:value2.. in meson command line options.
arg_str=get_option('dlb_pmd_args').strip()
if arg_str != ''
	dlb_pmd_args = arg_str.split(',')
	foreach arg: dlb_pmd_args
		opt_args = arg.split(':')
		if opt_args[0] not in dlb_pmd_opts
			err_str = 'Unsupported DLB PMD option ' + opt_args[0]
			err_str += ' Valid options are: bypass_fence, hw_credits_checks, sw_credits_checks, type_check'
			error(err_str)
		endif
	endforeach
endif

index = 0
foreach opt: dlb_pmd_opts
	val = dlb_pmd_default[index]
	foreach arg: dlb_pmd_args
		opt_args = arg.split(':')
		if opt == opt_args[0]
			if opt_args[1] == 'enable' or opt_args[1] == '1'
				val = '1'
			elif opt_args[1] == 'disable' or opt_args[1] == '0'
				val = '0'
			else
				err_str = 'Invalid DLB pmd option value: ' + arg + ' Valid values=enable/1/disable/0'
				error(err_str)
			endif
			break
		endif
	endforeach
	cflags += '-D' + dlb_pmd_defines[index] + '=' + val
	index = index + 1
endforeach
