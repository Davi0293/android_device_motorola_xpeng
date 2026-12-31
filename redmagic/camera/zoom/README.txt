The network that sharpens zoomed photos (../jni/zoom.cpp), compiled for this phone's NPU: Hexagon V68, Snapdragon 888+.

What:     realesr-general-x4v3 of Real-ESRGAN (https://github.com/xinntao/Real-ESRGAN, release v0.2.5.0), BSD-3-Clause, see LICENSE-Real-ESRGAN.txt
Changed:  only the brightness comes out, as 16 layers of 256 x 256 (4 x 4 pixels for each one that goes in); weights in 8 bits, one scale per
          filter, layers between in 16 bits, calibrated with photos
Compiled: on the phone, by ONNX Runtime 1.29.0 with Qualcomm's QNN 2.42.0 (libQnnHtpPrepare.so is needed for that only)
Files:    zoom_ctx.onnx names zoom_ctx_qnn.bin. An NPU library older than 2.42 does not load them.
Speed:    33 ms for one tile of 256 x 256; a photo with 2x zoom has 63 of them, with 4x 20
Exact to: 46.6 dB against the network in floating point
