// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Camera/camera.h>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace tour {

glm::mat4 MakeInfReversedZProjRH(float fovY_radians, float aspectWbyH, float zNear) {
    float f = 1.0f / tan(fovY_radians / 2.0f);
    return glm::mat4(f / aspectWbyH,
                     0.0f,
                     0.0f,
                     0.0f,
                     0.0f,
                     f,
                     0.0f,
                     0.0f,
                     0.0f,
                     0.0f,
                     0.0f,
                     -1.0f,
                     0.0f,
                     0.0f,
                     zNear,
                     0.0f);
}

glm::mat4 MakeReversedZProjRH(float fovY_radians, float aspectWbyH, float zNear, float zFar) {
    assert(zFar > zNear && zNear > 0.0f);
    float f = 1.0f / tan(fovY_radians / 2.0f);
    return glm::mat4(f / aspectWbyH,
                     0.0f,
                     0.0f,
                     0.0f,
                     0.0f,
                     f,
                     0.0f,
                     0.0f,
                     0.0f,
                     0.0f,
                     zNear / (zFar - zNear),
                     -1.0f,
                     0.0f,
                     0.0f,
                     zNear * zFar / (zFar - zNear),
                     0.0f);
}

Camera::Camera(tour::CameraPositionerInterface& positioner) : positioner_(&positioner) {
    proj_ = glm::mat4(1.0f);
}
glm::mat4 Camera::getViewMatrix() const {
    return positioner_->getViewMatrix();
}
glm::vec3 Camera::getPosition() const {
    return positioner_->getPosition();
}
glm::mat4 Camera::getProjMatrix() const {
    return proj_;
}
void Camera::setOrtho2D(float width, float height) {
    proj_ = glm::ortho(0.0f, width, 0.0f, height, -1.0f, 1.0f);
}
void Camera::setPerspective(float fovY, float aspect, float zNear, float zFar) {
    proj_ = tour::MakeReversedZProjRH(fovY, aspect, zNear, zFar);
}
void Camera::setOrtho3D(float halfH, float aspect, float zNear, float zFar) {
    assert(halfH > 0.0f && zFar > zNear && zNear > 0.0f);
    // Reversed-Z via swapped glm near/far args ([zNear, zFar] -> [1, 0],
    // matching tour::MakeReversedZProjRH). GL-convention Y-up like
    // setPerspective: the frame-uniform layer applies the Vulkan Y-flip.
    proj_ = glm::orthoRH_ZO(-halfH * aspect, halfH * aspect, -halfH, halfH, zFar, zNear);
}
CameraPositioner_FirstPerson::CameraPositioner_FirstPerson(const glm::dvec3& pos,
                                                           const glm::dvec3& target,
                                                           const glm::vec3& up) {
    lookAt(pos, target, up);
}

void tour::CameraPositioner_FirstPerson::update(double deltaSeconds,
                                                const glm::vec2& mousePos,
                                                bool mousePressed) {
    // Right-stick look: same euler mapping as the mouse path
    // (x = yaw right+, y = pitch), scaled by stick rate * dt.
    const glm::vec2 stick = movement_.stickLook_;
    if (stick != glm::vec2(0.0f)) {
        const glm::vec2 euler = stick * stickLookSpeed_ * static_cast<float>(deltaSeconds);
        const glm::quat deltaQuat = glm::quat(glm::vec3(-euler.y, euler.x, 0.0f));
        cameraOrientation_ = deltaQuat * cameraOrientation_;
        cameraOrientation_ = glm::normalize(cameraOrientation_);
        setUpVector(up_);
    }
    if (mousePressed) {
        const glm::vec2 delta = mousePos - mousePos_;
        // Mouse deltas are already per-frame displacements (NDC units
        // moved since the last update) - NOT a rate. The old
        // `* deltaSeconds` made look speed framerate-dependent (2x fps =
        // 2x slower turning per second for the same physical movement);
        // rotation tracks displacement only. (The stick path below IS a
        // deflection rate and keeps its * dt.)
        const glm::quat deltaQuat =
            glm::quat(glm::vec3(-rotationSpeed_ * delta.y, rotationSpeed_ * delta.x, 0.0f));

        cameraOrientation_ = deltaQuat * cameraOrientation_;
        cameraOrientation_ = glm::normalize(cameraOrientation_);
        setUpVector(up_);
    }
    mousePos_ = mousePos;

    const glm::mat4 v = glm::mat4_cast(cameraOrientation_);

    const glm::vec3 forward = -glm::vec3(v[0][2], v[1][2], v[2][2]);
    const glm::vec3 right = glm::vec3(v[0][0], v[1][0], v[2][0]);
    const glm::vec3 up = glm::cross(right, forward);

    glm::vec3 accel(0.0f);

    if (movement_.forward_)
        accel += forward;
    if (movement_.backward_)
        accel -= forward;

    if (movement_.left_)
        accel -= right;
    if (movement_.right_)
        accel += right;

    if (movement_.up_)
        accel += up;
    if (movement_.down_)
        accel -= up;

    // Analog gamepad move (left stick camera-relative + trigger vertical),
    // full deflection ~= one digital key press.
    accel += right * movement_.stickMove_.x;
    accel += forward * movement_.stickMove_.y;
    accel += up * movement_.vertical_;

    if (movement_.fastSpeed_)
        accel *= fastCoef_;

    if (accel == glm::vec3(0)) {
        // decelerate naturally according to the damping value
        moveSpeed_ -=
            moveSpeed_ * std::min((1.0f / damping_) * static_cast<float>(deltaSeconds), 1.0f);
    } else {
        // acceleration
        moveSpeed_ += accel * acceleration_ * static_cast<float>(deltaSeconds);
        const float maxSpeed = movement_.fastSpeed_ ? maxSpeed_ * fastCoef_ : maxSpeed_;
        if (glm::length(moveSpeed_) > maxSpeed)
            moveSpeed_ = glm::normalize(moveSpeed_) * maxSpeed;
    }

    const glm::dvec3 displacement = glm::dvec3(moveSpeed_) * deltaSeconds;
    cameraPosition_ += displacement;
    integratedMotion_ += displacement;
}

glm::mat4 tour::CameraPositioner_FirstPerson::getViewMatrix() const {
    const glm::mat4 t = glm::translate(glm::mat4(1.0f), -getPosition());
    const glm::mat4 r = glm::mat4_cast(cameraOrientation_);
    return r * t;
}

glm::vec3 tour::CameraPositioner_FirstPerson::getPosition() const {
    return glm::vec3(cameraPosition_);
}

void tour::CameraPositioner_FirstPerson::setPosition(const glm::dvec3& pos) {
    cameraPosition_ = pos;
}
void tour::CameraPositioner_FirstPerson::setSpeed(const glm::vec3& speed) {
    moveSpeed_ = speed;
}
void tour::CameraPositioner_FirstPerson::resetMousePosition(const glm::vec2& p) {
    mousePos_ = p;
}
void tour::CameraPositioner_FirstPerson::setUpVector(const glm::vec3& up) {
    const glm::vec3 dir = getForward();
    cameraOrientation_ = glm::lookAt(glm::vec3(0), dir, ResolveLookAtUp({}, dir, up));
}
void tour::CameraPositioner_FirstPerson::lookAt(const glm::dvec3& pos,
                                                const glm::dvec3& target,
                                                const glm::vec3& up) {
    cameraPosition_ = pos;
    // Subtract before rounding. At a large float eye even a unit offset
    // can collapse onto the eye and produce a singular view.
    const glm::vec3 delta(target - pos);
    const auto dir = glm::dot(delta, delta) > 0.f ? delta : getForward();
    up_ = ResolveLookAtUp({}, dir, up);
    cameraOrientation_ = glm::lookAt(glm::vec3(0), dir, up_);
    // Every explicit framing is a SPAWN (Configure defaults + env pins,
    // authored scene cameras, the generic fit) — re-anchor the reset()
    // snapshot to the LAST pose set this way so the camera reset returns
    // to the actual scene spawn, not the ctor's stale default. up_ is
    // assigned too: the degenerate framings resolve a horizontal up
    // (tour::ResolveLookAtUp), and leaving the (0,1,0) default there would
    // cross NaNs in setUpVector on the first mouselook after the spawn.
    starting_pos = cameraPosition_;
    starting_cameraOrientation = cameraOrientation_;
    starting_up = up_;
}
glm::vec3 tour::CameraPositioner_FirstPerson::getForward() const {
    const glm::mat4 rot = glm::mat4_cast(cameraOrientation_);
    return -glm::vec3(rot[0][2], rot[1][2], rot[2][2]);
}
glm::quat tour::CameraPositioner_FirstPerson::getOrientation() const {
    return cameraOrientation_;
}
glm::vec3 tour::CameraPositioner_FirstPerson::getEulerDegrees() const {
    return glm::degrees(glm::eulerAngles(cameraOrientation_));
}
void tour::CameraPositioner_FirstPerson::reset() {
    cameraOrientation_ = starting_cameraOrientation;
    cameraPosition_ = starting_pos;
    up_ = starting_up;
    // Kill the glide as well: velocity at the spawn is zero by
    // definition, and the damping decay would otherwise keep the camera
    // drifting away from the just-restored pose.
    moveSpeed_ = glm::vec3(0.0f);
}

} // namespace tour
