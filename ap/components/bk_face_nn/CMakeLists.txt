set(incs include src ${CMAKE_CURRENT_LIST_DIR}/../../face)
set(srcs)

if (CONFIG_TFLITE_MICRO AND CONFIG_NPU)
	list(APPEND srcs
		src/box.c
		src/AvdkDetectionModel.cc
		src/AvdkMultiModel.cc
		src/FaceRecognitionModel.cc
		src/FaceDetectionRuntime.cc
		src/FaceVerifyRuntime.cc
		src/nn_vfs.c
		src/xzh_face_core.cc
	)
endif()

set(priv_req bk_common avdk_utils bk_tflite_micro bk_frame_buffer fatfs bk_vfs)

armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}" PRIV_REQUIRES "${priv_req}")

if (CONFIG_TFLITE_MICRO AND CONFIG_NPU)
	target_compile_definitions(${COMPONENT_LIB} PRIVATE
		FACE_RECOG_DETECT_MODEL_SD_PATH=\"/sd0/tflite/face_detection_int8_vela.tflite\"
		FACE_RECOG_VERIFY_MODEL_SD_PATH=\"/sd0/tflite/face_verify_int8_vela.tflite\"
		TF_LITE_STATIC_MEMORY
		TF_LITE_DISABLE_X86_NEON
		TF_LITE_USE_CTIME
		TF_LITE_USE_GLOBAL_CMATH_FUNCTIONS
		CMSIS_NN
		KERNELS_OPTIMIZED_FOR_SPEED
	)
	target_compile_options(${COMPONENT_LIB} PRIVATE
		-Wno-unused-parameter
		-Wno-unused-variable
		-Wno-write-strings
	)
endif()
