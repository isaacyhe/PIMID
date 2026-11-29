# PIMID's PE device in a Linux guest (OS mode): the target regions of x86-64 images run on the PEs of a
# /dev/pimid0 context. guest/omptarget/build_llvm.sh copies this directory to offload/plugins-nextgen/pimid,
# with libpimid (guest/libpimid), the driver's interface (guest/driver/pimid.h) and the PE runtime's launch record
# (guest/omptarget/pe/pimid_omp_pe.h) in src/.
add_target_library(omptarget.rtl.pimid pimid)

target_sources(omptarget.rtl.pimid PRIVATE src/rtl.cpp src/libpimid.c)

target_include_directories(omptarget.rtl.pimid PRIVATE
                           ${LIBOMPTARGET_INCLUDE_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/src)
