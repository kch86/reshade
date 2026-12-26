#pragma once

#include <DirectXMath.h>

struct FpsCamera
{
	void init(float fov, float aspect);
	void place(DirectX::XMVECTOR pos);
	void look_at(DirectX::XMVECTOR pos, DirectX::XMVECTOR target, DirectX::XMVECTOR up);
	void rotate(float deltaX, float deltaY);
	void move_forward(float step);
	void move_lateral(float step);
	void set_fov(float fov);

	DirectX::XMVECTOR get_pos();
	DirectX::XMMATRIX get_view_transform();
	DirectX::XMMATRIX get_viewproj();
	void normalize();

private:
	DirectX::XMMATRIX view;
	DirectX::XMMATRIX proj;
	DirectX::XMVECTOR pos;

	float fov;
	float aspect;
};

struct GameCamera
{
	void set_view(DirectX::XMFLOAT3X4 &affine_view);
	void set_viewproj(DirectX::XMMATRIX &viewproj);

	DirectX::XMVECTOR get_pos();
	DirectX::XMMATRIX& get_viewproj();

private:
	DirectX::XMVECTOR pos;
	DirectX::XMMATRIX view;
	DirectX::XMMATRIX viewproj;
};

// the inverse of a view projection matrix loses a lot of precision far away from the origin, because the rows of z and w
// are almost the same. these two avoid that. matrices are row major, with the translation in the last column.

// drops z from a (world) view projection matrix, which makes it affine.
// world = inverse(remove_depth(viewproj)) * remove_depth(wvp)
DirectX::XMMATRIX remove_depth(const DirectX::XMMATRIX &viewproj);

// from the screen to the world, but relative to the camera at pos. for the directions of camera rays
DirectX::XMMATRIX get_inverse_viewproj_at_camera(const DirectX::XMMATRIX &viewproj, DirectX::FXMVECTOR pos);

// moves a draw from one camera to another. from and to are view projection matrices.
// the depth range of the draw is kept, so depth biased draws still work.
// returns false if the draw wasn't made with a perspective camera, like the 2d parts of the ui.
// if check_camera is set, it also returns false if the draw doesn't seem to use the from camera, like the faces of a cube map
bool change_camera(
	const DirectX::XMMATRIX &from,
	const DirectX::XMMATRIX &to,
	bool check_camera,
	DirectX::XMMATRIX &wvp,
	DirectX::XMMATRIX &out_world);
