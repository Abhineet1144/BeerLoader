/* Beer OpenGL (BGL): GL types for the guest-facing entry points.
 *
 * The scalar and pointer types come from the Khronos headers (glcorearb.h declares no functions unless
 * GL_GLEXT_PROTOTYPES is defined). Their sizes match Win64: GLsizeiptr/GLintptr are 64-bit, GLenum 32-bit.
 * Callback types are redefined with the Windows calling convention: the guest's callbacks are ms_abi. */
#pragma once
#include <GL/glcorearb.h>

typedef double GLclampd;   /* OpenGL 1.0-1.1 types absent from glcorearb.h */

typedef void (__attribute__((ms_abi)) *BGL_GLDEBUGPROC)(GLenum source, GLenum type, GLuint id, GLenum severity,
                                                         GLsizei length, const GLchar *message, const void *user);
typedef BGL_GLDEBUGPROC BGL_GLDEBUGPROCARB;
typedef BGL_GLDEBUGPROC BGL_GLDEBUGPROCKHR;
typedef void (__attribute__((ms_abi)) *BGL_GLDEBUGPROCAMD)(GLuint id, GLenum category, GLenum severity,
                                                            GLsizei length, const GLchar *message, void *user);
typedef void (__attribute__((ms_abi)) *BGL_GLVULKANPROCNV)(void);
