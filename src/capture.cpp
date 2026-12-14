#include "capture.h"
#include "desktop.h"
#include "log.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <cstring>

namespace pd {

static std::string narrow(const wchar_t *w) {
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	std::string s(n > 0 ? n - 1 : 0, '\0');
	if (n > 1)
		WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

namespace {
struct FoundOutput {
	OutputInfo info;
	ComPtr<IDXGIAdapter1> adapter;
	ComPtr<IDXGIOutput> output;
};

std::vector<FoundOutput> enumerate() {
	std::vector<FoundOutput> list;
	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return list;
	ComPtr<IDXGIAdapter1> adapter;
	for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
		DXGI_ADAPTER_DESC1 ad{};
		adapter->GetDesc1(&ad);
		ComPtr<IDXGIOutput> output;
		for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
			DXGI_OUTPUT_DESC od{};
			output->GetDesc(&od);
			if (!od.AttachedToDesktop)
				continue;
			FoundOutput f;
			f.info.index = int(list.size());
			f.info.adapterName = narrow(ad.Description);
			f.info.deviceName = narrow(od.DeviceName);
			f.info.vendorId = ad.VendorId;
			f.info.rect = od.DesktopCoordinates;
			f.info.primary = od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0;
			f.adapter = adapter;
			f.output = output;
			list.push_back(std::move(f));
		}
	}
	return list;
}

// HDR 下 Windows 把 SDR 内容的白色放在“SDR 内容亮度”滑块对应的亮度上。
// 返回该白色在 scRGB 里的值（1.0 = 80 尼特），取不到返回 0
float querySdrWhite(const wchar_t *gdiDeviceName) {
	UINT32 pathCount = 0, modeCount = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
		return 0;
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(),
	                       nullptr) != ERROR_SUCCESS)
		return 0;
	for (UINT32 i = 0; i < pathCount; ++i) {
		const auto &p = paths[i];
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
		source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		source.header.size = sizeof(source);
		source.header.adapterId = p.sourceInfo.adapterId;
		source.header.id = p.sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
		    wcscmp(source.viewGdiDeviceName, gdiDeviceName) != 0)
			continue;
		DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
		white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
		white.header.size = sizeof(white);
		white.header.adapterId = p.targetInfo.adapterId;
		white.header.id = p.targetInfo.id;
		// SDRWhiteLevel 以 1000 表示 80 尼特
		if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
			return float(white.SDRWhiteLevel) / 1000.0f;
	}
	return 0;
}

// 全屏三角形；像素着色器按像素读取 FP16 画面，除以 SDR 白色，截断到 [0,1]，再做 sRGB 编码。
// Windows 在 HDR 下按分段 sRGB 曲线把 SDR 内容转成线性，这里用同一条曲线转回去，
// SDR 界面的像素值能原样还原；超过 SDR 白色的 HDR 高光会被截掉
const char *kHdrShader = R"(
float4 vs(uint id : SV_VertexID) : SV_Position {
	float2 t = float2((id << 1) & 2, id & 2);
	return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
cbuffer Params : register(b0) { float invWhite; float3 pad; }
Texture2D<float4> tex : register(t0);
float4 ps(float4 pos : SV_Position) : SV_Target {
	float3 c = saturate(tex.Load(int3(pos.xy, 0)).rgb * invWhite);
	float3 s = c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
	return float4(s, 1);
}
)";

ComPtr<ID3DBlob> compileHdr(const char *entry, const char *target) {
	ComPtr<ID3DBlob> code, errors;
	HRESULT hr = D3DCompile(kHdrShader, strlen(kHdrShader), "hdr", nullptr, nullptr, entry, target,
	                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (FAILED(hr)) {
		log("HDR 转换着色器编译失败 {}: {}", hexhr(hr),
		    errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
		return nullptr;
	}
	return code;
}
} // namespace

std::vector<OutputInfo> listOutputs() {
	std::vector<OutputInfo> result;
	for (auto &f : enumerate())
		result.push_back(f.info);
	return result;
}

bool DesktopCapture::open(int outputIndex) {
	close();
	auto outputs = enumerate();
	const FoundOutput *chosen = nullptr;
	for (auto &f : outputs) {
		if ((outputIndex < 0 && f.info.primary) || f.info.index == outputIndex) {
			chosen = &f;
			break;
		}
	}
	if (!chosen) {
		// 一个显示器都没有时由调用方记日志（会反复重试，这里不刷屏）
		if (!outputs.empty())
			log("找不到显示器 {}", outputIndex);
		return false;
	}
	mAdapter = chosen->adapter;
	mOutput = chosen->output;
	vendorId = chosen->info.vendorId;
	adapterName = chosen->info.adapterName;
	this->outputIndex = chosen->info.index; // 参数同名，必须写 this->
	isPrimary = chosen->info.primary;
	desktopRect = chosen->info.rect;
	mPointer = PointerState{};

	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	// VIDEO_SUPPORT：FFmpeg 的 D3D11 硬件上下文和视频处理器都需要
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
	HRESULT hr = D3D11CreateDevice(mAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
	                               ARRAYSIZE(levels), D3D11_SDK_VERSION, &mDevice, nullptr,
	                               &mContext);
	if (FAILED(hr)) {
		log("D3D11CreateDevice 失败 {}", hexhr(hr));
		return false;
	}
	ComPtr<ID3D11Multithread> mt;
	if (SUCCEEDED(mContext.As(&mt)))
		mt->SetMultithreadProtected(TRUE);

	log("截屏显示器 {}（{}），显卡 {}", chosen->info.index, chosen->info.deviceName, adapterName);
	return reopenDuplication();
}

bool DesktopCapture::reopenDuplication() {
	mDup.Reset();
	// 桌面切换（锁屏、UAC、回到桌面）后复制会失效，要在新桌面上重新开始；只有 SYSTEM 能切到 Winlogon
	syncThreadDesktop();
	HRESULT hr = E_FAIL;
	ComPtr<IDXGIOutput5> out5;
	if (SUCCEEDED(mOutput.As(&out5))) {
		// HDR 桌面是 FP16，列出 FP16 就能拿到原始画面自己转换；SDR 桌面仍然给 BGRA8
		const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
		hr = out5->DuplicateOutput1(mDevice.Get(), 0, ARRAYSIZE(formats), formats, &mDup);
	}
	if (!mDup) {
		ComPtr<IDXGIOutput1> out1;
		if (SUCCEEDED(mOutput.As(&out1)))
			hr = out1->DuplicateOutput(mDevice.Get(), &mDup);
	}
	if (!mDup) {
		log("DuplicateOutput 失败 {}", hexhr(hr));
		return false;
	}
	DXGI_OUTDUPL_DESC dd{};
	mDup->GetDesc(&dd);
	width = int(dd.ModeDesc.Width);
	height = int(dd.ModeDesc.Height);
	log("桌面复制已开始 {}x{}，刷新率 {}/{}", width, height, dd.ModeDesc.RefreshRate.Numerator,
	    dd.ModeDesc.RefreshRate.Denominator);
	return true;
}

void DesktopCapture::release() {
	mDup.Reset();
	mFrameRtv.Reset();
	mFrame.Reset();
	mHdrSrv.Reset();
	mHdrFrame.Reset();
	mHdr = false;
	mPointer = PointerState{};
}

void DesktopCapture::close() {
	release();
	mHdrParams.Reset();
	mHdrPs.Reset();
	mHdrVs.Reset();
	mSdrWhiteUploaded = 0;
	mContext.Reset();
	mDevice.Reset();
	mOutput.Reset();
	mAdapter.Reset();
}

DesktopCapture::Result DesktopCapture::acquire(UINT timeoutMs, int64_t &presentQpc,
                                               bool &pointerChanged) {
	pointerChanged = false;
	if (!mDup)
		return Result::Lost;
	DXGI_OUTDUPL_FRAME_INFO info{};
	ComPtr<IDXGIResource> resource;
	HRESULT hr = mDup->AcquireNextFrame(timeoutMs, &info, &resource);
	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
		return Result::Timeout;
	if (FAILED(hr)) {
		log("AcquireNextFrame 失败 {}，重新建立桌面复制", hexhr(hr));
		mDup.Reset();
		return Result::Lost;
	}

	// 指针：位置只在 LastMouseUpdateTime 非 0 时有效；Visible 为假表示指针不在这块屏上或被隐藏
	if (info.LastMouseUpdateTime.QuadPart != 0) {
		const bool visible = info.PointerPosition.Visible != FALSE;
		const POINT pos = info.PointerPosition.Position;
		if (visible != mPointer.visible ||
		    (visible && (pos.x != mPointer.pos.x || pos.y != mPointer.pos.y)))
			pointerChanged = true;
		mPointer.visible = visible;
		if (visible)
			mPointer.pos = pos;
	}
	if (info.PointerShapeBufferSize > 0) {
		mPointer.shape.resize(info.PointerShapeBufferSize);
		UINT required = 0;
		hr = mDup->GetFramePointerShape(UINT(mPointer.shape.size()), mPointer.shape.data(), &required,
		                                &mPointer.shapeInfo);
		if (SUCCEEDED(hr)) {
			++mPointer.shapeVersion;
			pointerChanged = true;
		}
	}

	Result result = Result::Timeout;
	// LastPresentTime 为 0 表示只有鼠标指针变化，画面没变
	if (info.LastPresentTime.QuadPart != 0) {
		ComPtr<ID3D11Texture2D> tex;
		if (SUCCEEDED(resource.As(&tex))) {
			D3D11_TEXTURE2D_DESC src{};
			tex->GetDesc(&src);
			const bool hdr = src.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
			if (hdr != mHdr) {
				mHdr = hdr;
				if (hdr) {
					updateSdrWhite(true);
					log("显示器开着 HDR，自己把画面转成 SDR，SDR 白色 {} 尼特", int(mSdrWhite * 80 + 0.5f));
				} else {
					mHdrSrv.Reset();
					mHdrFrame.Reset();
				}
			}
			// 交给后面（指针叠加、转 NV12）的始终是 8 位画面
			const DXGI_FORMAT frameFormat = hdr ? DXGI_FORMAT_B8G8R8A8_UNORM : src.Format;
			D3D11_TEXTURE2D_DESC cur{};
			if (mFrame)
				mFrame->GetDesc(&cur);
			if (!mFrame || cur.Width != src.Width || cur.Height != src.Height ||
			    cur.Format != frameFormat) {
				D3D11_TEXTURE2D_DESC d{};
				d.Width = src.Width;
				d.Height = src.Height;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.Format = frameFormat;
				d.SampleDesc.Count = 1;
				d.Usage = D3D11_USAGE_DEFAULT;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
				mFrameRtv.Reset();
				mFrame.Reset();
				hr = mDevice->CreateTexture2D(&d, nullptr, &mFrame);
				if (FAILED(hr))
					log("创建画面纹理失败 {}", hexhr(hr));
			}
			if (mFrame) {
				bool ok = true;
				if (hdr)
					ok = convertHdr(tex.Get(), src);
				else
					mContext->CopyResource(mFrame.Get(), tex.Get());
				if (ok) {
					presentQpc = info.LastPresentTime.QuadPart;
					result = Result::Frame;
				}
			}
		}
	}
	mDup->ReleaseFrame();
	return result;
}

void DesktopCapture::updateSdrWhite(bool force) {
	// 用户随时可能拖“SDR 内容亮度”滑块，而桌面复制不会因此中断，所以隔一秒查一次
	const ULONGLONG now = GetTickCount64();
	if (!force && now - mSdrWhiteCheckedAt < 1000)
		return;
	mSdrWhiteCheckedAt = now;
	DXGI_OUTPUT_DESC od{};
	if (!mOutput || FAILED(mOutput->GetDesc(&od)))
		return;
	const float white = querySdrWhite(od.DeviceName);
	if (white <= 0) {
		if (force)
			log("读取 SDR 白色亮度失败，按 80 尼特处理");
		return;
	}
	if (!force && white != mSdrWhite)
		log("SDR 白色亮度变为 {} 尼特", int(white * 80 + 0.5f));
	mSdrWhite = white;
}

bool DesktopCapture::initHdrPipeline() {
	if (mHdrPs)
		return true;
	auto vs = compileHdr("vs", "vs_4_0");
	auto ps = compileHdr("ps", "ps_4_0");
	if (!vs || !ps)
		return false;
	HRESULT hr = mDevice->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
	                                         &mHdrVs);
	if (SUCCEEDED(hr))
		hr = mDevice->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &mHdrPs);
	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = 16;
	bd.Usage = D3D11_USAGE_DEFAULT;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	if (SUCCEEDED(hr))
		hr = mDevice->CreateBuffer(&bd, nullptr, &mHdrParams);
	if (FAILED(hr)) {
		log("HDR 转换初始化失败 {}", hexhr(hr));
		mHdrVs.Reset();
		mHdrPs.Reset();
		mHdrParams.Reset();
		return false;
	}
	mSdrWhiteUploaded = 0;
	return true;
}

bool DesktopCapture::convertHdr(ID3D11Texture2D *src, const D3D11_TEXTURE2D_DESC &desc) {
	if (!initHdrPipeline())
		return false;
	HRESULT hr = S_OK;
	// 桌面复制给的纹理不一定能当着色器输入，先复制一份
	D3D11_TEXTURE2D_DESC cur{};
	if (mHdrFrame)
		mHdrFrame->GetDesc(&cur);
	if (!mHdrFrame || cur.Width != desc.Width || cur.Height != desc.Height) {
		D3D11_TEXTURE2D_DESC d{};
		d.Width = desc.Width;
		d.Height = desc.Height;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = desc.Format;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		mHdrSrv.Reset();
		mHdrFrame.Reset();
		hr = mDevice->CreateTexture2D(&d, nullptr, &mHdrFrame);
		if (SUCCEEDED(hr))
			hr = mDevice->CreateShaderResourceView(mHdrFrame.Get(), nullptr, &mHdrSrv);
		if (FAILED(hr)) {
			log("创建 HDR 画面纹理失败 {}", hexhr(hr));
			mHdrSrv.Reset();
			mHdrFrame.Reset();
			return false;
		}
	}
	if (!mFrameRtv) {
		hr = mDevice->CreateRenderTargetView(mFrame.Get(), nullptr, &mFrameRtv);
		if (FAILED(hr)) {
			log("创建画面渲染目标失败 {}", hexhr(hr));
			return false;
		}
	}
	mContext->CopyResource(mHdrFrame.Get(), src);

	updateSdrWhite(false);
	if (mSdrWhite != mSdrWhiteUploaded) {
		const float params[4] = {1.0f / mSdrWhite, 0, 0, 0};
		mContext->UpdateSubresource(mHdrParams.Get(), 0, nullptr, params, 0, 0);
		mSdrWhiteUploaded = mSdrWhite;
	}

	// 指针绘制也用这个上下文，它每次会设好自己要的全部状态；这里同样把用到的状态都设一遍
	D3D11_VIEWPORT vp{0, 0, float(desc.Width), float(desc.Height), 0, 1};
	ID3D11RenderTargetView *rtv = mFrameRtv.Get();
	ID3D11ShaderResourceView *srv = mHdrSrv.Get();
	mContext->OMSetRenderTargets(1, &rtv, nullptr);
	mContext->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	mContext->RSSetViewports(1, &vp);
	mContext->RSSetState(nullptr);
	mContext->IASetInputLayout(nullptr);
	mContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	mContext->VSSetShader(mHdrVs.Get(), nullptr, 0);
	mContext->PSSetShader(mHdrPs.Get(), nullptr, 0);
	mContext->PSSetConstantBuffers(0, 1, mHdrParams.GetAddressOf());
	mContext->PSSetShaderResources(0, 1, &srv);
	mContext->Draw(3, 0);

	ID3D11ShaderResourceView *nullSrv = nullptr;
	mContext->PSSetShaderResources(0, 1, &nullSrv);
	mContext->OMSetRenderTargets(0, nullptr, nullptr);
	return true;
}

bool Nv12Converter::init(ID3D11Device *device, ID3D11DeviceContext *context, int inW, int inH,
                         int outW, int outH) {
	reset();
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&mVideoDevice))) ||
	    FAILED(context->QueryInterface(IID_PPV_ARGS(&mVideoContext)))) {
		log("显卡不支持 D3D11 视频接口");
		return false;
	}
	D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
	cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
	cd.InputWidth = UINT(inW);
	cd.InputHeight = UINT(inH);
	cd.OutputWidth = UINT(outW);
	cd.OutputHeight = UINT(outH);
	cd.InputFrameRate = {60, 1};
	cd.OutputFrameRate = {60, 1};
	cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
	HRESULT hr = mVideoDevice->CreateVideoProcessorEnumerator(&cd, &mEnum);
	if (SUCCEEDED(hr))
		hr = mVideoDevice->CreateVideoProcessor(mEnum.Get(), 0, &mProcessor);
	if (FAILED(hr)) {
		log("创建视频处理器失败 {}", hexhr(hr));
		return false;
	}

	auto *vp = mProcessor.Get();
	ComPtr<ID3D11VideoContext1> vc1;
	if (SUCCEEDED(mVideoContext.As(&vc1))) {
		vc1->VideoProcessorSetStreamColorSpace1(vp, 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
		vc1->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
	} else {
		D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{}, out{};
		in.RGB_Range = 0; // 0-255
		out.YCbCr_Matrix = 1; // BT.709
		out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
		mVideoContext->VideoProcessorSetStreamColorSpace(vp, 0, &in);
		mVideoContext->VideoProcessorSetOutputColorSpace(vp, &out);
	}
	mVideoContext->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
	mVideoContext->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
	// 编码器的纹理可能比画面大（Intel QSV 按 16 对齐，1080 变 1088），只画到左上角 outW×outH，
	// 不然画面会被拉伸，编码器再裁掉多出来的部分
	mOutRect = RECT{0, 0, outW, outH};
	mVideoContext->VideoProcessorSetOutputTargetRect(vp, TRUE, &mOutRect);
	mVideoContext->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &mOutRect);
	return true;
}

bool Nv12Converter::convert(ID3D11Texture2D *src, ID3D11Texture2D *dst, UINT dstSlice) {
	auto in = mInputViews.find(src);
	if (in == mInputViews.end()) {
		D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{};
		d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
		ComPtr<ID3D11VideoProcessorInputView> view;
		HRESULT hr = mVideoDevice->CreateVideoProcessorInputView(src, mEnum.Get(), &d, &view);
		if (FAILED(hr)) {
			log("CreateVideoProcessorInputView 失败 {}", hexhr(hr));
			return false;
		}
		in = mInputViews.emplace(src, std::make_pair(ComPtr<ID3D11Texture2D>(src), view)).first;
	}

	auto key = std::make_pair(dst, dstSlice);
	auto out = mOutputViews.find(key);
	if (out == mOutputViews.end()) {
		D3D11_TEXTURE2D_DESC td{};
		dst->GetDesc(&td);
		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC d{};
		if (td.ArraySize > 1) {
			d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
			d.Texture2DArray.FirstArraySlice = dstSlice;
			d.Texture2DArray.ArraySize = 1;
		} else {
			d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		}
		ComPtr<ID3D11VideoProcessorOutputView> view;
		HRESULT hr = mVideoDevice->CreateVideoProcessorOutputView(dst, mEnum.Get(), &d, &view);
		if (FAILED(hr)) {
			log("CreateVideoProcessorOutputView 失败 {}", hexhr(hr));
			return false;
		}
		out = mOutputViews.emplace(key, std::make_pair(ComPtr<ID3D11Texture2D>(dst), view)).first;
	}

	D3D11_VIDEO_PROCESSOR_STREAM stream{};
	stream.Enable = TRUE;
	stream.pInputSurface = in->second.second.Get();
	HRESULT hr = mVideoContext->VideoProcessorBlt(mProcessor.Get(), out->second.second.Get(), 0, 1,
	                                              &stream);
	if (FAILED(hr)) {
		log("VideoProcessorBlt 失败 {}", hexhr(hr));
		return false;
	}
	return true;
}

void Nv12Converter::reset() {
	mInputViews.clear();
	mOutputViews.clear();
	mProcessor.Reset();
	mEnum.Reset();
	mVideoContext.Reset();
	mVideoDevice.Reset();
}

} // namespace pd
