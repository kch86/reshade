#include "camera.h"

using namespace DirectX;

constexpr uint32_t right = 0;
constexpr uint32_t up = 1;
constexpr uint32_t look = 2;

void FpsCamera::init(float _fov, float _aspect)
{
	fov = _fov;
	aspect = _aspect;
	proj = XMMatrixTranspose(XMMatrixPerspectiveFovLH(fov, aspect, 0.1f, 5000.0f));
	view = XMMatrixIdentity();
	pos = XMVectorZero();

	view.r[right] = XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f);
	view.r[up] = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
	view.r[look] = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
}

void FpsCamera::place(XMVECTOR _pos)
{
	pos = _pos;
}

void FpsCamera::look_at(XMVECTOR _pos, XMVECTOR target, XMVECTOR _up)
{
	pos = _pos;

	XMVECTOR L = XMVector3Normalize(target - pos);
	XMVECTOR R = XMVector3Cross(L, _up);
	XMVECTOR U = XMVector3Cross(R, L);

	view.r[right] = R;
	view.r[up] = U;
	view.r[look] = L;
}

void FpsCamera::rotate(float deltaX, float deltaY)
{
	//allow rotation on the up vector (z)
	if (fabs(deltaX) > 0.0f)
	{
		XMMATRIX R = XMMatrixRotationZ(deltaX);
		view.r[right] = XMVector3Transform(view.r[right], R);
		view.r[up] = XMVector3Transform(view.r[up], R);
		view.r[look] = XMVector3Transform(view.r[look], R);
	}		

	// now rotate on the side vector (x)
	if (fabs(deltaY) > 0.0f)
	{
		XMMATRIX R = XMMatrixRotationAxis(view.r[right], deltaY);
		view.r[up] = XMVector3Transform(view.r[up], R);
		view.r[look] = XMVector3Transform(view.r[look], R);
	}
}

void FpsCamera::move_forward(float step)
{
	pos += view.r[look] * step;
}

void FpsCamera::move_lateral(float step)
{
	pos += view.r[right] * step;
}

void FpsCamera::set_fov(float _fov)
{
	if (fov != _fov)
	{
		fov = _fov;
		proj = XMMatrixTranspose(XMMatrixPerspectiveFovLH(fov, aspect, 0.1f, 5000.0f));
	}
}

DirectX::XMVECTOR FpsCamera::get_pos()
{
	return pos;
}

DirectX::XMMATRIX FpsCamera::get_view_transform()
{
	normalize();
	return view;
}

DirectX::XMMATRIX FpsCamera::get_viewproj()
{
	normalize();

	auto dot = [](XMVECTOR &a, XMVECTOR &b) {
		return XMVectorGetX(XMVector3Dot(a, b));
	};

	float x = -dot(pos, view.r[right]);
	float y = -dot(pos, view.r[up]);
	float z = -dot(pos, view.r[look]);

	view.r[right] = XMVectorSetW(view.r[right], x);
	view.r[up] = XMVectorSetW(view.r[up], y);
	view.r[look] = XMVectorSetW(view.r[look], z);

	// we have row vectors so invert the mult order
	return proj * view;
}

void FpsCamera::normalize()
{
	view.r[look] = XMVector3Normalize(view.r[look]);

	view.r[up] = XMVector3Cross(view.r[right], view.r[look]);
	view.r[up] = XMVector3Normalize(view.r[up]);

	view.r[right] = XMVector3Cross(view.r[look], view.r[up]);
	view.r[right] = XMVector3Normalize(view.r[right]);
}

void GameCamera::set_view(DirectX::XMFLOAT3X4 &affine_view)
{
	view = XMMATRIX(
			XMLoadFloat4((XMFLOAT4 *)affine_view.m[0]),
			XMLoadFloat4((XMFLOAT4 *)affine_view.m[1]),
			XMLoadFloat4((XMFLOAT4 *)affine_view.m[2]),
			XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f));
	view = XMMatrixTranspose(view);
	view = XMMatrixInverse(0, view);
}

void GameCamera::set_viewproj(DirectX::XMMATRIX &_viewproj)
{
	viewproj = _viewproj;
}

DirectX::XMVECTOR GameCamera::get_pos()
{
	return view.r[3];
}

DirectX::XMMATRIX& GameCamera::get_viewproj()
{
	return viewproj;
}

XMMATRIX remove_depth(const XMMATRIX &viewproj)
{
	return XMMATRIX(viewproj.r[0], viewproj.r[1], viewproj.r[3], XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f));
}

XMMATRIX get_inverse_viewproj_at_camera(const XMMATRIX &viewproj, FXMVECTOR pos)
{
	// with the camera at the origin, only z has a translation
	const float depth_offset = XMVectorGetX(XMVector3Dot(viewproj.r[2], pos)) + XMVectorGetW(viewproj.r[2]);
	return XMMatrixInverse(nullptr, XMMATRIX(
		XMVectorSetW(viewproj.r[0], 0.0f),
		XMVectorSetW(viewproj.r[1], 0.0f),
		XMVectorSetW(viewproj.r[2], depth_offset),
		XMVectorSetW(viewproj.r[3], 0.0f)));
}

// rotation, mirroring and uniform scale
static bool is_rigid(const XMMATRIX &world)
{
	const XMMATRIX axes = XMMatrixTranspose(world);

	const float xx = XMVectorGetX(XMVector3Dot(axes.r[0], axes.r[0]));
	const float yy = XMVectorGetX(XMVector3Dot(axes.r[1], axes.r[1]));
	const float zz = XMVectorGetX(XMVector3Dot(axes.r[2], axes.r[2]));
	const float xy = XMVectorGetX(XMVector3Dot(axes.r[0], axes.r[1]));
	const float xz = XMVectorGetX(XMVector3Dot(axes.r[0], axes.r[2]));
	const float yz = XMVectorGetX(XMVector3Dot(axes.r[1], axes.r[2]));

	const float tolerance = 0.02f * xx;
	return fabs(yy - xx) < tolerance && fabs(zz - xx) < tolerance &&
		fabs(xy) < tolerance && fabs(xz) < tolerance && fabs(yz) < tolerance;
}

bool change_camera(const XMMATRIX &from, const XMMATRIX &to, bool check_camera, XMMATRIX &wvp, XMMATRIX &out_world)
{
	const XMVECTOR last_row = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);

	// a perspective projection only scales and offsets the view depth, which is also in w: z = w * scale + offset
	const float w_length_sq = XMVectorGetX(XMVector3Dot(wvp.r[3], wvp.r[3]));
	if (w_length_sq < 1e-8f)
		return false;

	const float depth_scale = XMVectorGetX(XMVector3Dot(wvp.r[2], wvp.r[3])) / w_length_sq;
	const XMVECTOR depth_rest = wvp.r[2] - wvp.r[3] * depth_scale;
	const float depth_offset = XMVectorGetW(depth_rest);
	if (XMVectorGetX(XMVector3Dot(depth_rest, depth_rest)) > w_length_sq * 1e-6f)
		return false;

	XMVECTOR determinant;
	const XMMATRIX from_inverse = XMMatrixInverse(&determinant, remove_depth(from));
	if (fabs(XMVectorGetX(determinant)) < 1e-8f)
		return false;

	// matrices are row major, so mult happens right to left
	const XMMATRIX world = from_inverse * remove_depth(wvp);
	if (check_camera && !is_rigid(world))
		return false;

	const XMMATRIX moved = remove_depth(to) * world;
	wvp.r[0] = moved.r[0];
	wvp.r[1] = moved.r[1];
	wvp.r[2] = moved.r[2] * depth_scale + last_row * depth_offset;
	wvp.r[3] = moved.r[2];
	out_world = world;
	return true;
}
