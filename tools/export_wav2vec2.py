"""Export facebook/wav2vec2-base-960h (character CTC) to ONNX + int8 quantized copy."""
import json, torch
from transformers import Wav2Vec2ForCTC, Wav2Vec2Processor
from onnxruntime.quantization import quantize_dynamic, QuantType

name = "facebook/wav2vec2-base-960h"
model = Wav2Vec2ForCTC.from_pretrained(name).eval()
proc = Wav2Vec2Processor.from_pretrained(name)
dummy = torch.randn(1, 16000 * 4)
torch.onnx.export(model, dummy, "w2v.onnx", input_names=["input_values"], output_names=["logits"],
                  dynamic_axes={"input_values": {1: "samples"}, "logits": {1: "frames"}},
                  opset_version=17, dynamo=False)
quantize_dynamic("w2v.onnx", "wav2vec2-base-960h-int8.onnx", weight_type=QuantType.QInt8)
vocab = proc.tokenizer.get_vocab()
json.dump(vocab, open("wav2vec2-vocab.json", "w"), indent=1, sort_keys=True)
print(vocab)
