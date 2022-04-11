

XQUIC_INC_PATH_STR="/home/ftt/xquic/include"
XQUIC_LIB_PATH_STR="/home/ftt/xquic/build/libxquic.so"
# DEFINE_LIBEVENT_PATH="/Users/fantaotao/data/work/code/libevent/build"

cmake -DBUILD_XQUIC_TEST=1 -DXQUIC_INC_PATH=${XQUIC_INC_PATH_STR} -DXQUIC_LIB_PATH=${XQUIC_LIB_PATH_STR} ..