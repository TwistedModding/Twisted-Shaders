#pragma once

namespace SkinTextures
{
	struct Resource
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		bool reconstructNormal = false;
		std::string error;
	};
	Resource Load(ID3D11Device* a_device, const std::string& a_path);
	/// Decodes and validates a DDS once, returning its source format (UNKNOWN for an empty path).
	DXGI_FORMAT Validate(const std::string& a_path);
}
