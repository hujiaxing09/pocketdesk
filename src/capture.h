#pragma once
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace pd {

using Microsoft::WRL::ComPtr;

struct OutputInfo {
	int index = 0;
	std::string adapterName;
	std::string deviceName;
	UINT vendorId = 0;
	RECT rect{};
	bool primary = false;
};

// 鼠标指针：位置相对于被截取的显示器；形状变化时 shapeVersion 加一
struct PointerState {
	bool visible = false;
	POINT pos{};
	uint64_t shapeVersion = 0;
	DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
	std::vector<uint8_t> shape;
};

// 列出所有连接到桌面的显示器（按显卡、输出顺序编号）
std::vector<OutputInfo> listOutputs();

// DXGI Desktop Duplication：画面始终留在显卡里
class DesktopCapture {
public:
	enum class Result { Frame, Timeout, Lost };

	// outputIndex < 0 表示主显示器
	bool open(int outputIndex);
	void close();
	// 没人看时释放桌面复制和画面纹理，保留 D3D 设备，下次 reopenDuplication 即可继续。
	// 不反复重建设备：NVIDIA 的 nvspcap64.dll 每建一次设备就多占一个共享内存和互斥量句柄，不会释放
	void release();
	// 拿到新画面时把它复制到 frame()，presentQpc 是该画面的呈现时间（QPC）；
	// 指针移动或换形状时 pointerChanged 为 true（画面本身可能没变）
	Result acquire(UINT timeoutMs, int64_t &presentQpc, bool &pointerChanged);
	// Lost 之后调用；安全桌面（UAC、锁屏）期间会一直失败，需要隔一会儿重试
	bool reopenDuplication();

	ID3D11Device *device() const { return mDevice.Get(); }
	ID3D11DeviceContext *context() const { return mContext.Get(); }
	ID3D11Texture2D *frame() const { return mFrame.Get(); }
	bool hasDuplication() const { return mDup != nullptr; }

	const PointerState &pointer() const { return mPointer; }

	int width = 0, height = 0;
	int outputIndex = -1;
	bool isPrimary = false;
	RECT desktopRect{}; // 这块显示器在虚拟桌面上的位置（物理像素）
	UINT vendorId = 0;
	std::string adapterName;

private:
	// HDR 显示器：桌面是 FP16 线性 scRGB，自己转成 8 位 sRGB 写进 mFrame。
	// 系统自带的 FP16→BGRA8 转换不考虑“SDR 内容亮度”，画面会发灰发白
	bool convertHdr(ID3D11Texture2D *src, const D3D11_TEXTURE2D_DESC &desc);
	bool initHdrPipeline();
	void updateSdrWhite(bool force);

	ComPtr<IDXGIAdapter1> mAdapter;
	ComPtr<IDXGIOutput> mOutput;
	ComPtr<ID3D11Device> mDevice;
	ComPtr<ID3D11DeviceContext> mContext;
	ComPtr<IDXGIOutputDuplication> mDup;
	ComPtr<ID3D11Texture2D> mFrame;
	ComPtr<ID3D11RenderTargetView> mFrameRtv;
	PointerState mPointer;

	bool mHdr = false; // 上一帧是不是 FP16
	ComPtr<ID3D11Texture2D> mHdrFrame;
	ComPtr<ID3D11ShaderResourceView> mHdrSrv;
	ComPtr<ID3D11VertexShader> mHdrVs;
	ComPtr<ID3D11PixelShader> mHdrPs;
	ComPtr<ID3D11Buffer> mHdrParams;
	float mSdrWhite = 1.0f; // SDR 白色在 scRGB 里的值（1.0 = 80 尼特）
	float mSdrWhiteUploaded = 0.0f;
	ULONGLONG mSdrWhiteCheckedAt = 0;
};

// 用 D3D11 视频处理器把 BGRA 转成 NV12（BT.709 有限范围），需要时顺便缩放
class Nv12Converter {
public:
	bool init(ID3D11Device *device, ID3D11DeviceContext *context, int inW, int inH, int outW,
	          int outH);
	bool convert(ID3D11Texture2D *src, ID3D11Texture2D *dst, UINT dstSlice);
	void reset();

private:
	ComPtr<ID3D11VideoDevice> mVideoDevice;
	ComPtr<ID3D11VideoContext> mVideoContext;
	ComPtr<ID3D11VideoProcessorEnumerator> mEnum;
	ComPtr<ID3D11VideoProcessor> mProcessor;
	RECT mOutRect{};
	std::map<ID3D11Texture2D *, std::pair<ComPtr<ID3D11Texture2D>, ComPtr<ID3D11VideoProcessorInputView>>>
	    mInputViews;
	std::map<std::pair<ID3D11Texture2D *, UINT>,
	         std::pair<ComPtr<ID3D11Texture2D>, ComPtr<ID3D11VideoProcessorOutputView>>>
	    mOutputViews;
};

} // namespace pd
