#include "pch.h"
#include "EffectsProfiler.h"

namespace Magpie {

void EffectsProfiler::Start(ID3D11Device* d3dDevice, uint32_t passCount) noexcept {
	assert(!IsProfiling() && passCount > 0);

	_passQueries.resize(passCount);

	D3D11_QUERY_DESC desc{ .Query = D3D11_QUERY_TIMESTAMP_DISJOINT };
	d3dDevice->CreateQuery(&desc, _disjointQuery.put());

	desc.Query = D3D11_QUERY_TIMESTAMP;
	d3dDevice->CreateQuery(&desc, _startQuery.put());
	for (winrt::com_ptr<ID3D11Query>& query : _passQueries) {
		d3dDevice->CreateQuery(&desc, query.put());
	}
}

void EffectsProfiler::Stop() noexcept {
	_disjointQuery = nullptr;
	_startQuery = nullptr;
	_passQueries.clear();
}

bool EffectsProfiler::IsProfiling() const noexcept {
	return (bool)_disjointQuery;
}

void EffectsProfiler::SetPassCount(ID3D11Device* d3dDevice, uint32_t passCount) noexcept {
	if (!IsProfiling()) {
		return;
	}

	assert(passCount > 0);
	const uint32_t oldPassCount = (uint32_t)_passQueries.size();

	if (passCount == oldPassCount) {
		return;
	}

	_passQueries.resize(passCount);
	
	if (passCount > oldPassCount) {
		D3D11_QUERY_DESC desc{ .Query = D3D11_QUERY_TIMESTAMP };
		for (uint32_t i = oldPassCount; i < passCount; ++i) {
			d3dDevice->CreateQuery(&desc, _passQueries[i].put());
		}
	}
}

void EffectsProfiler::OnBeginEffects(ID3D11DeviceContext* d3dDC) noexcept {
	if (!IsProfiling()) {
		return;
	}

	d3dDC->Begin(_disjointQuery.get());
	d3dDC->End(_startQuery.get());

	_curPass = 0;
}

void EffectsProfiler::OnEndPass(ID3D11DeviceContext* d3dDC) noexcept {
	if (!IsProfiling()) {
		return;
	}

	d3dDC->End(_passQueries[_curPass++].get());
}

void EffectsProfiler::OnEndEffects(ID3D11DeviceContext* d3dDC) noexcept {
	if (!IsProfiling()) {
		return;
	}

	d3dDC->End(_disjointQuery.get());
}

template <typename T>
static bool TryGetQueryData(ID3D11DeviceContext* d3dDC, ID3D11Query* query, T& data,
	std::chrono::steady_clock::time_point deadline
) noexcept {
	do {
		const HRESULT result = d3dDC->GetData(query, &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		if (result != S_FALSE) {
			return result == S_OK;
		}
		SwitchToThread();
	} while (std::chrono::steady_clock::now() < deadline);
	return false;
}

void EffectsProfiler::QueryTimings(ID3D11DeviceContext* d3dDC) noexcept {
	if (!IsProfiling() || !_startQuery) {
		return;
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
	D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
	uint64_t prevTimestamp = 0;
	if (!TryGetQueryData(d3dDC, _disjointQuery.get(), disjointData, deadline) ||
		disjointData.Disjoint || !disjointData.Frequency ||
		!TryGetQueryData(d3dDC, _startQuery.get(), prevTimestamp, deadline)) {
		return;
	}

	const float toMS = 1000.0f / disjointData.Frequency;
	SmallVector<float> timings;
	timings.resize(_passQueries.size());
	for (size_t i = 0; i < _passQueries.size(); ++i) {
		uint64_t timestamp = 0;
		if (!_passQueries[i] || !TryGetQueryData(d3dDC, _passQueries[i].get(), timestamp, deadline) ||
			timestamp < prevTimestamp) {
			return;
		}
		timings[i] = (timestamp - prevTimestamp) * toMS;
		prevTimestamp = timestamp;
	}
	auto lock = _timingsLock.lock_exclusive();
	_timings = std::move(timings);
}

SmallVector<float> EffectsProfiler::GetTimings() noexcept {
	auto lock = _timingsLock.lock_exclusive();

	// 没有渲染新帧时 _timings 为空
	SmallVector<float> result = std::move(_timings);
	_timings.clear();
	return result;
}

}
