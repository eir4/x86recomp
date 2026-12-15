// Windows Imaging Component (windowscodecs), the part games use to read an
// image file into memory: the imaging factory, a decoder for one file, its
// first frame, and a format converter to 32 bits per pixel BGRA. Decoding
// is done by ffmpeg (PNG, JPEG, BMP, ...).
//
//   CoCreateInstance(CLSID_WICImagingFactory[2], IID_IWICImagingFactory)
//   factory->CreateDecoderFromFilename(path, NULL, GENERIC_READ, 0, &decoder)
//   decoder->GetFrame(0, &frame)
//   factory->CreateFormatConverter(&conv)
//   conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, None, NULL, 0, Custom)
//   conv->GetSize(&w, &h); conv->CopyPixels(NULL, stride, bytes, buffer)
//
// What is not here fails by name (an unimplemented method is fatal, like
// any other HLE import): streams, encoders, palettes, metadata, scalers,
// other pixel formats than 32bppBGRA (straight alpha, as the PNG decoder of
// Windows gives it), and the CopyPixels rectangle is honoured.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/kernel32_state.h"
#include "runtime/hle/win32.h"
#include "runtime/log.h"

namespace recomp::hle {
namespace {

using guest::GUID;

constexpr GUID kCLSID_WICImagingFactory = {0xCACAF262, 0x9370, 0x4615, {0xA1, 0x3B, 0x9F, 0x55, 0x39, 0xDA, 0x4C, 0x0A}};
constexpr GUID kCLSID_WICImagingFactory2 = {0x317D06E8, 0x5F24, 0x433D, {0xBD, 0xF7, 0x79, 0xCE, 0x68, 0xD8, 0xAB, 0xC2}};
constexpr GUID kIID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIID_IWICImagingFactory = {0xEC5EC8A9, 0xC395, 0x4314, {0x9C, 0x77, 0x54, 0xD7, 0xA9, 0x35, 0xFF, 0x70}};
constexpr GUID kIID_IWICBitmapDecoder = {0x9EDDE9E7, 0x8DEE, 0x47EA, {0x99, 0xDF, 0xE6, 0xFA, 0xF2, 0xED, 0x44, 0xBF}};
constexpr GUID kIID_IWICBitmapSource = {0x00000120, 0xA8F2, 0x4877, {0xBA, 0x0A, 0xFD, 0x2B, 0x66, 0x45, 0xFB, 0x94}};
constexpr GUID kIID_IWICBitmapFrameDecode = {0x3B16811B, 0x6A43, 0x4EC9, {0xA8, 0x13, 0x3D, 0x93, 0x0C, 0x13, 0xB9, 0x40}};
constexpr GUID kIID_IWICFormatConverter = {0x00000301, 0xA8F2, 0x4877, {0xBA, 0x0A, 0xFD, 0x2B, 0x66, 0x45, 0xFB, 0x94}};
// GUID_WICPixelFormat32bppBGRA
constexpr GUID kPixelBGRA = {0x6FDDC324, 0x4E03, 0x4BFE, {0xB1, 0x85, 0x3D, 0x77, 0x76, 0x8D, 0xC9, 0x0F}};

constexpr uint32_t S_OK = 0, E_NOINTERFACE = 0x80004002, E_POINTER = 0x80004003,
                   E_INVALIDARG = 0x80070057, WINCODEC_ERR_FILENOTFOUND = 0x80070002,
                   WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT = 0x88982F80,
                   WINCODEC_ERR_NOTINITIALIZED = 0x88982F8C,
                   WINCODEC_ERR_BADIMAGE = 0x88982F60,
                   WINCODEC_ERR_FRAMEMISSING = 0x88982F62,
                   WINCODEC_ERR_INSUFFICIENTBUFFER = 0x88982F8B;

// A decoded picture: BGRA, tightly packed.
struct Picture {
  int w = 0, h = 0;
  std::vector<uint8_t> bgra;
};

// The first picture of an image file, 0 on success.
uint32_t DecodeFile(const std::string& host_path, Picture* out) {
  AVFormatContext* fmt = nullptr;
  if (avformat_open_input(&fmt, host_path.c_str(), nullptr, nullptr) < 0) return WINCODEC_ERR_FILENOTFOUND;
  uint32_t hr = WINCODEC_ERR_BADIMAGE;
  AVCodecContext* dec = nullptr;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  SwsContext* sws = nullptr;
  do {
    if (avformat_find_stream_info(fmt, nullptr) < 0) break;
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (si < 0) break;
    const AVCodec* codec = avcodec_find_decoder(fmt->streams[si]->codecpar->codec_id);
    if (!codec) break;
    dec = avcodec_alloc_context3(codec);
    if (!dec || avcodec_parameters_to_context(dec, fmt->streams[si]->codecpar) < 0) break;
    if (avcodec_open2(dec, codec, nullptr) < 0) break;
    bool got = false;
    while (!got && av_read_frame(fmt, pkt) >= 0) {
      if (pkt->stream_index == si && avcodec_send_packet(dec, pkt) >= 0)
        got = avcodec_receive_frame(dec, frame) >= 0;
      av_packet_unref(pkt);
    }
    if (!got) {  // a decoder that holds its picture until flushed
      avcodec_send_packet(dec, nullptr);
      got = avcodec_receive_frame(dec, frame) >= 0;
    }
    if (!got || frame->width <= 0 || frame->height <= 0) break;
    sws = sws_getContext(frame->width, frame->height, AVPixelFormat(frame->format), frame->width,
                         frame->height, AV_PIX_FMT_BGRA, SWS_POINT, nullptr, nullptr, nullptr);
    if (!sws) break;
    out->w = frame->width;
    out->h = frame->height;
    out->bgra.assign(size_t(out->w) * size_t(out->h) * 4, 0);
    uint8_t* dst[4] = {out->bgra.data(), nullptr, nullptr, nullptr};
    int dst_stride[4] = {out->w * 4, 0, 0, 0};
    sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, dst_stride);
    hr = S_OK;
  } while (false);
  sws_freeContext(sws);
  av_frame_free(&frame);
  av_packet_free(&pkt);
  avcodec_free_context(&dec);
  avformat_close_input(&fmt);
  return hr;
}

// One object for decoder, frame and converter: what a bitmap source needs.
struct Factory : com::Object {};
struct Decoder : com::Object {
  std::string path;
};
struct Source : com::Object {  // a frame, or a converter once initialised
  std::shared_ptr<Picture> pic;
  bool converter = false;
};

uint32_t FactoryVtable() {
  return com::Vtable(
      "windowscodecs.dll", "IWICImagingFactory",
      {"QueryInterface", "AddRef", "Release", "CreateDecoderFromFilename",
       "CreateDecoderFromStream", "CreateDecoderFromFileHandle", "CreateComponentInfo",
       "CreateDecoder", "CreateEncoder", "CreatePalette", "CreateFormatConverter",
       "CreateBitmapScaler", "CreateBitmapClipper", "CreateBitmapFlipRotator", "CreateStream",
       "CreateColorContext", "CreateColorTransformer", "CreateBitmap", "CreateBitmapFromSource",
       "CreateBitmapFromSourceRect", "CreateBitmapFromMemory", "CreateBitmapFromHBITMAP",
       "CreateBitmapFromHICON", "CreateComponentEnumerator",
       "CreateFastMetadataEncoderFromDecoder", "CreateFastMetadataEncoderFromFrameDecode",
       "CreateQueryWriter", "CreateQueryWriterFromReader"});
}
uint32_t DecoderVtable() {
  return com::Vtable("windowscodecs.dll", "IWICBitmapDecoder",
                     {"QueryInterface", "AddRef", "Release", "QueryCapability", "Initialize",
                      "GetContainerFormat", "GetDecoderInfo", "CopyPalette",
                      "GetMetadataQueryReader", "GetPreview", "GetColorContexts", "GetThumbnail",
                      "GetFrameCount", "GetFrame"});
}
uint32_t FrameVtable() {
  return com::Vtable("windowscodecs.dll", "IWICBitmapFrameDecode",
                     {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat",
                      "GetResolution", "CopyPalette", "CopyPixels", "GetMetadataQueryReader",
                      "GetColorContexts", "GetThumbnail"});
}
uint32_t ConverterVtable() {
  return com::Vtable("windowscodecs.dll", "IWICFormatConverter",
                     {"QueryInterface", "AddRef", "Release", "GetSize", "GetPixelFormat",
                      "GetResolution", "CopyPalette", "CopyPixels", "Initialize", "CanConvert"});
}

template <typename T>
T* Self(Ctx& c, const char* iface) {
  T* o = com::As<T>(uint32_t(Arg(c, 0)));
  if (!o) FatalF("%s call on unknown object %08X", iface, uint32_t(Arg(c, 0)));
  return o;
}

uint32_t Qi(Ctx& c, std::initializer_list<const GUID*> accepted) {
  const uint32_t iid = uint32_t(Arg(c, 1)), out = uint32_t(Arg(c, 2));
  if (!out) return E_POINTER;
  if (com::GuidEq(iid, kIID_IUnknown)) accepted = {&kIID_IUnknown};
  for (const GUID* g : accepted) {
    if (com::GuidEq(iid, *g) || com::GuidEq(iid, kIID_IUnknown)) {
      com::AddRef(uint32_t(Arg(c, 0)));
      Wr32(out, uint32_t(Arg(c, 0)));
      return S_OK;
    }
  }
  Wr32(out, 0);
  return E_NOINTERFACE;
}

uint32_t CreateFactory(uint32_t iid, uint32_t* out) {
  if (!com::GuidEq(iid, kIID_IWICImagingFactory) && !com::GuidEq(iid, kIID_IUnknown)) {
    *out = 0;
    return E_NOINTERFACE;
  }
  *out = com::Publish(std::make_shared<Factory>(), FactoryVtable());
  return S_OK;
}
com::CoClassRegistrar reg_factory{kCLSID_WICImagingFactory, &CreateFactory};
com::CoClassRegistrar reg_factory2{kCLSID_WICImagingFactory2, &CreateFactory};

// ---- IWICImagingFactory -----------------------------------------------------

HLE_NAMED("windowscodecs.dll", "IWICImagingFactory::QueryInterface", Fac_QueryInterface, 3) {
  return Qi(c, {&kIID_IWICImagingFactory});
}
HLE_NAMED("windowscodecs.dll", "IWICImagingFactory::AddRef", Fac_AddRef, 1) { return com::AddRef(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICImagingFactory::Release", Fac_Release, 1) { return com::Release(uint32_t(Arg(c, 0))); }

// (this, wzFilename, pguidVendor, dwDesiredAccess, metadataOptions, ppIDecoder)
HLE_NAMED("windowscodecs.dll", "IWICImagingFactory::CreateDecoderFromFilename", Fac_CreateDecoderFromFilename, 6) {
  Self<Factory>(c, "IWICImagingFactory");
  const uint32_t out = uint32_t(Arg(c, 5));
  if (!out) return E_POINTER;
  Wr32(out, 0);
  if (!Arg(c, 1)) return E_INVALIDARG;
  auto d = std::make_shared<Decoder>();
  d->path = HostPath(NarrowPath(GWStr(uint32_t(Arg(c, 1)))));
  // The file is read now, as Windows opens it now: a missing one fails here.
  Picture probe;
  if (uint32_t hr = DecodeFile(d->path, &probe)) return hr;
  Wr32(out, com::Publish(d, DecoderVtable()));
  return S_OK;
}

// (this, ppIFormatConverter)
HLE_NAMED("windowscodecs.dll", "IWICImagingFactory::CreateFormatConverter", Fac_CreateFormatConverter, 2) {
  Self<Factory>(c, "IWICImagingFactory");
  const uint32_t out = uint32_t(Arg(c, 1));
  if (!out) return E_POINTER;
  auto s = std::make_shared<Source>();
  s->converter = true;
  Wr32(out, com::Publish(s, ConverterVtable()));
  return S_OK;
}

// ---- IWICBitmapDecoder ------------------------------------------------------

HLE_NAMED("windowscodecs.dll", "IWICBitmapDecoder::QueryInterface", Dec_QueryInterface, 3) {
  return Qi(c, {&kIID_IWICBitmapDecoder});
}
HLE_NAMED("windowscodecs.dll", "IWICBitmapDecoder::AddRef", Dec_AddRef, 1) { return com::AddRef(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICBitmapDecoder::Release", Dec_Release, 1) { return com::Release(uint32_t(Arg(c, 0))); }

// (this, pCount)
HLE_NAMED("windowscodecs.dll", "IWICBitmapDecoder::GetFrameCount", Dec_GetFrameCount, 2) {
  Self<Decoder>(c, "IWICBitmapDecoder");
  if (!Arg(c, 1)) return E_POINTER;
  Wr32(uint32_t(Arg(c, 1)), 1);
  return S_OK;
}

// (this, index, ppIBitmapFrame)
HLE_NAMED("windowscodecs.dll", "IWICBitmapDecoder::GetFrame", Dec_GetFrame, 3) {
  Decoder* d = Self<Decoder>(c, "IWICBitmapDecoder");
  const uint32_t out = uint32_t(Arg(c, 2));
  if (!out) return E_POINTER;
  Wr32(out, 0);
  if (Arg(c, 1) != 0) return WINCODEC_ERR_FRAMEMISSING;
  auto pic = std::make_shared<Picture>();
  if (uint32_t hr = DecodeFile(d->path, pic.get())) return hr;
  auto s = std::make_shared<Source>();
  s->pic = pic;
  Wr32(out, com::Publish(s, FrameVtable()));
  return S_OK;
}

// ---- IWICBitmapSource: the frame and the converter -----------------------------

uint32_t SourceGetSize(Ctx& c, const char* iface) {
  Source* s = Self<Source>(c, iface);
  if (!Arg(c, 1) || !Arg(c, 2)) return E_POINTER;
  if (!s->pic) return WINCODEC_ERR_NOTINITIALIZED;
  Wr32(uint32_t(Arg(c, 1)), uint32_t(s->pic->w));
  Wr32(uint32_t(Arg(c, 2)), uint32_t(s->pic->h));
  return S_OK;
}

uint32_t SourceGetPixelFormat(Ctx& c, const char* iface) {
  Source* s = Self<Source>(c, iface);
  if (!Arg(c, 1)) return E_POINTER;
  if (!s->pic) return WINCODEC_ERR_NOTINITIALIZED;
  const uint32_t dst = uint32_t(Arg(c, 1));
  Wr32(dst, kPixelBGRA.Data1);
  Wr16(dst + 4, kPixelBGRA.Data2);
  Wr16(dst + 6, kPixelBGRA.Data3);
  for (int i = 0; i < 8; i++) Wr8(dst + 8 + uint32_t(i), kPixelBGRA.Data4[i]);
  return S_OK;
}

// (this, prc, cbStride, cbBufferSize, pbBuffer); prc is {X, Y, Width, Height}
uint32_t SourceCopyPixels(Ctx& c, const char* iface) {
  Source* s = Self<Source>(c, iface);
  if (!s->pic) return WINCODEC_ERR_NOTINITIALIZED;
  const uint32_t prc = uint32_t(Arg(c, 1)), stride = uint32_t(Arg(c, 2)), size = uint32_t(Arg(c, 3)),
                 buf = uint32_t(Arg(c, 4));
  if (!buf) return E_POINTER;
  int x = 0, y = 0, w = s->pic->w, h = s->pic->h;
  if (prc) {
    x = int32_t(Rd32(prc));
    y = int32_t(Rd32(prc + 4));
    w = int32_t(Rd32(prc + 8));
    h = int32_t(Rd32(prc + 12));
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > s->pic->w || y + h > s->pic->h) return E_INVALIDARG;
  }
  const uint32_t row = uint32_t(w) * 4;
  if (stride < row) return E_INVALIDARG;
  if (uint64_t(stride) * uint64_t(h - 1) + row > size) return WINCODEC_ERR_INSUFFICIENTBUFFER;
  for (int r = 0; r < h; r++) {
    const uint8_t* src = s->pic->bgra.data() + (size_t(y + r) * size_t(s->pic->w) + size_t(x)) * 4;
    std::memcpy(GPtr(buf + uint32_t(r) * stride), src, row);
  }
  return S_OK;
}

HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::QueryInterface", Frm_QueryInterface, 3) {
  return Qi(c, {&kIID_IWICBitmapFrameDecode, &kIID_IWICBitmapSource});
}
HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::AddRef", Frm_AddRef, 1) { return com::AddRef(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::Release", Frm_Release, 1) { return com::Release(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::GetSize", Frm_GetSize, 3) { return SourceGetSize(c, "IWICBitmapFrameDecode"); }
HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::GetPixelFormat", Frm_GetPixelFormat, 2) { return SourceGetPixelFormat(c, "IWICBitmapFrameDecode"); }
HLE_NAMED("windowscodecs.dll", "IWICBitmapFrameDecode::CopyPixels", Frm_CopyPixels, 5) { return SourceCopyPixels(c, "IWICBitmapFrameDecode"); }

HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::QueryInterface", Cnv_QueryInterface, 3) {
  return Qi(c, {&kIID_IWICFormatConverter, &kIID_IWICBitmapSource});
}
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::AddRef", Cnv_AddRef, 1) { return com::AddRef(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::Release", Cnv_Release, 1) { return com::Release(uint32_t(Arg(c, 0))); }
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::GetSize", Cnv_GetSize, 3) { return SourceGetSize(c, "IWICFormatConverter"); }
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::GetPixelFormat", Cnv_GetPixelFormat, 2) { return SourceGetPixelFormat(c, "IWICFormatConverter"); }
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::CopyPixels", Cnv_CopyPixels, 5) { return SourceCopyPixels(c, "IWICFormatConverter"); }

// (this, pISource, dstFormat, dither, pIPalette, alphaThresholdPercent (a
// double: two words), paletteTranslate). Frames are 32bppBGRA already, so
// the one conversion kept is that format to itself.
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::Initialize", Cnv_Initialize, 8) {
  Source* s = Self<Source>(c, "IWICFormatConverter");
  Source* from = com::As<Source>(uint32_t(Arg(c, 1)));
  if (!from || !from->pic) return E_INVALIDARG;
  if (!Arg(c, 2) || !com::GuidEq(uint32_t(Arg(c, 2)), kPixelBGRA)) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
  s->pic = from->pic;
  return S_OK;
}
// (this, srcPixelFormat, pfCanConvert)
HLE_NAMED("windowscodecs.dll", "IWICFormatConverter::CanConvert", Cnv_CanConvert, 3) {
  Self<Source>(c, "IWICFormatConverter");
  if (!Arg(c, 1) || !Arg(c, 2)) return E_POINTER;
  Wr32(uint32_t(Arg(c, 2)), 1);
  return S_OK;
}

}  // namespace
}  // namespace recomp::hle
