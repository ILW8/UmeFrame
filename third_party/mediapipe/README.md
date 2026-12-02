# MediaPipe hand models (ONNX)

From Google's MediaPipe **Hand Landmarker** (`hand_landmarker.task`, float16, downloaded 2026-11-18 from
`https://storage.googleapis.com/mediapipe-models/hand_landmarker/hand_landmarker/float16/latest/hand_landmarker.task`),
licensed under the Apache License 2.0 (`LICENSE`, from the `mediapipe` 1.2.3 package). Converted to ONNX
with `tools/convert_mediapipe.sh` (tf2onnx 1.x, opset 17); weights unchanged apart from float16 -> float32.

| File | From | SHA-256 |
|---|---|---|
| `hand_detector.onnx` | `hand_detector.tflite` (945f713b…) | 09be41ea6e19249f0c1a45564813ecfbc57b401e22863f2d2f3ac8ca36ef140f |
| `hand_landmarks_detector.onnx` | `hand_landmarks_detector.tflite` (6acda74a…) | 5c35dc01a4c0f7502cbe9f756507cf90af857e74981d6ccce7aeaf1b4acf6006 |
| `palm_detection_lite.onnx` | `palm_detection_lite.tflite` (e9a4aadd…, storage.googleapis.com/mediapipe-assets) | 052b61e0d64de9a10cf349db7eee226a9ab18cfd77b32d37a51c64432d70cae7 |
| `hand_landmark_lite.onnx` | `hand_landmark_lite.tflite` (d7fde8ac…, storage.googleapis.com/mediapipe-assets) | 055c26e5b9f141d5be324b73fb5f78987546bc5f6ff7f8ce6a19d661e8d9b1dc |

Unlike the Meta, Valve and Mercury models (no redistribution licence, so users download those themselves), Apache 2.0
lets us ship these in the repo. The installer copies them to `~/.local/share/frame-hand-tracking/models/mediapipe`.
