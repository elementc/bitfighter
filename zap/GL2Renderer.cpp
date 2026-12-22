//------------------------------------------------------------------------------
// Copyright Chris Eykamp
// See LICENSE.txt for full copyright information
//------------------------------------------------------------------------------

#ifndef BF_USE_LEGACY_GL

#include "GL2Renderer.h"
#include "MathUtils.h"
#include "Point.h"
#include "glad/glad.h"
#include "SDL.h"

#include <memory>
#include <cstddef> // For size_t
#include <vector>
#include <cmath>

#ifdef __EMSCRIPTEN__
#  include <emscripten.h>
#endif

namespace Zap
{

GL2Renderer::GL2Renderer()
   : mStaticShader("static", "static.v.glsl", "static.f.glsl")
   , mDynamicShader("dynamic", "dynamic.v.glsl", "dynamic.f.glsl")
   , mTexturedShader("textured", "textured.v.glsl", "textured.f.glsl")
   , mColoredTextureShader("coloredTexture", "coloredTexture.v.glsl", "coloredTexture.f.glsl")
   , mTextureEnabled(false)
   , mAlpha(1.0f)
   , mPointSize(1.0f)
   , mCurrentShaderId(0)
   , mMatrixMode(MatrixType::ModelView)
{
   // Give each stack an identity matrix
   mModelViewMatrixStack.push(Matrix4());
   mProjectionMatrixStack.push(Matrix4());
	initRenderer();
}

GL2Renderer::~GL2Renderer()
{
	// Do nothing
}

void GL2Renderer::useShader(const Shader &shader)
{
   if(mCurrentShaderId != shader.getId())
   {
      glUseProgram(shader.getId());
      mCurrentShaderId = shader.getId();
   }
}

#ifdef __EMSCRIPTEN__
// WebGL rejects a draw when any enabled attribute has no buffer, even if the
// current program does not read it. Other shaders leave theirs enabled.
static void disableUnusedAttribs(const Shader &shader)
{
   static GLint maxAttribs = 0;
   if(maxAttribs == 0)
   {
      glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &maxAttribs);
      if(maxAttribs > 16)
         maxAttribs = 16;
   }

   bool used[16] = {};
   const AttributeName names[] = {
      AttributeName::VertexPosition,
      AttributeName::VertexColor,
      AttributeName::VertexUV
   };

   for(U32 n = 0; n < sizeof(names) / sizeof(names[0]); n++)
   {
      S32 loc = shader.getAttributeLocation(names[n]);
      if(loc >= 0 && loc < maxAttribs)
         used[loc] = true;
   }

   // glVertexAttribPointer does not re-enable an array. A static draw disables
   // vertexUV; the next glyph quad must turn it back on or every vertex
   // samples UV (0, 0) and the letter fills solid.
   for(GLint i = 0; i < maxAttribs; i++)
   {
      if(used[i])
         glEnableVertexAttribArray((GLuint)i);
      else
         glDisableVertexAttribArray((GLuint)i);
   }
}
#endif

// Static
void GL2Renderer::create()
{
   setInstance(std::unique_ptr<Renderer>(new GL2Renderer));
}

#ifdef __EMSCRIPTEN__
namespace
{

struct StrokePoint
{
   F32 x, y;
   F32 r, g, b, a;
};

static bool isLineRenderType(RenderType type)
{
   return type == RenderType::Lines || type == RenderType::LineStrip || type == RenderType::LineLoop;
}

static F32 strokePixelRatio()
{
   F32 scale = (F32)emscripten_get_device_pixel_ratio();
   if(scale < 1.0f)
      scale = 1.0f;
   return scale;
}

// Match the static/dynamic shaders: they force clip w to 1 and ignore z.
static void projectToScreen(const Matrix4 &mvp, F32 x, F32 y,
      F32 vpX, F32 vpY, F32 vpW, F32 vpH, F32 &sx, F32 &sy)
{
   const F32 *m = mvp.getData();
   F32 clipX = m[0] * x + m[4] * y + m[12];
   F32 clipY = m[1] * x + m[5] * y + m[13];
   sx = vpX + (clipX * 0.5f + 0.5f) * vpW;
   sy = vpY + (clipY * 0.5f + 0.5f) * vpH;
}

static void screenToNdc(F32 sx, F32 sy, F32 vpX, F32 vpY, F32 vpW, F32 vpH, F32 &nx, F32 &ny)
{
   nx = ((sx - vpX) / vpW) * 2.0f - 1.0f;
   ny = ((sy - vpY) / vpH) * 2.0f - 1.0f;
}

static void segmentNormal(const StrokePoint &a, const StrokePoint &b, F32 &nx, F32 &ny)
{
   F32 dx = b.x - a.x;
   F32 dy = b.y - a.y;
   F32 len = std::sqrt(dx * dx + dy * dy);
   if(len < 1.0e-4f)
   {
      nx = 0.0f;
      ny = 1.0f;
      return;
   }
   nx = -dy / len;
   ny =  dx / len;
}

// Offset a joint by `radius` pixels. Miter when the corner is mild, otherwise
// fall back to the outgoing normal so a spike does not shoot across the screen.
static void jointOffset(const StrokePoint *pts, U32 count, U32 index, bool closed,
      F32 radius, F32 &ox, F32 &oy)
{
   U32 prev = index;
   U32 next = index;
   if(closed)
   {
      prev = (index + count - 1) % count;
      next = (index + 1) % count;
   }
   else
   {
      if(index > 0)
         prev = index - 1;
      if(index + 1 < count)
         next = index + 1;
   }

   F32 n0x, n0y, n1x, n1y;
   segmentNormal(pts[prev], pts[index], n0x, n0y);
   segmentNormal(pts[index], pts[next], n1x, n1y);

   if(prev == index)
   {
      ox = n1x * radius;
      oy = n1y * radius;
      return;
   }
   if(next == index)
   {
      ox = n0x * radius;
      oy = n0y * radius;
      return;
   }

   F32 mx = n0x + n1x;
   F32 my = n0y + n1y;
   F32 mlen = std::sqrt(mx * mx + my * my);
   if(mlen < 1.0e-4f)
   {
      ox = n1x * radius;
      oy = n1y * radius;
      return;
   }

   mx /= mlen;
   my /= mlen;
   F32 dot = mx * n0x + my * n0y;
   if(dot < 0.2f)
   {
      ox = n1x * radius;
      oy = n1y * radius;
      return;
   }

   F32 scale = 1.0f / dot;
   if(scale > 4.0f)
      scale = 4.0f;
   ox = mx * radius * scale;
   oy = my * radius * scale;
}

static void appendTriangle(std::vector<F32> &pos, std::vector<F32> &col,
      F32 vpX, F32 vpY, F32 vpW, F32 vpH,
      F32 ax, F32 ay, F32 ar, F32 ag, F32 ab, F32 aa,
      F32 bx, F32 by, F32 br, F32 bg, F32 bb, F32 ba,
      F32 cx, F32 cy, F32 cr, F32 cg, F32 cb, F32 ca)
{
   F32 nx, ny;
   screenToNdc(ax, ay, vpX, vpY, vpW, vpH, nx, ny);
   pos.push_back(nx); pos.push_back(ny);
   col.push_back(ar); col.push_back(ag); col.push_back(ab); col.push_back(aa);

   screenToNdc(bx, by, vpX, vpY, vpW, vpH, nx, ny);
   pos.push_back(nx); pos.push_back(ny);
   col.push_back(br); col.push_back(bg); col.push_back(bb); col.push_back(ba);

   screenToNdc(cx, cy, vpX, vpY, vpW, vpH, nx, ny);
   pos.push_back(nx); pos.push_back(ny);
   col.push_back(cr); col.push_back(cg); col.push_back(cb); col.push_back(ca);
}

static void appendBand(std::vector<F32> &pos, std::vector<F32> &col,
      F32 vpX, F32 vpY, F32 vpW, F32 vpH,
      const StrokePoint &a, const StrokePoint &b,
      F32 aLx, F32 aLy, F32 aRx, F32 aRy, F32 aAlphaScale,
      F32 bLx, F32 bLy, F32 bRx, F32 bRy, F32 bAlphaScale)
{
   appendTriangle(pos, col, vpX, vpY, vpW, vpH,
         aLx, aLy, a.r, a.g, a.b, a.a * aAlphaScale,
         aRx, aRy, a.r, a.g, a.b, a.a * aAlphaScale,
         bLx, bLy, b.r, b.g, b.b, b.a * bAlphaScale);
   appendTriangle(pos, col, vpX, vpY, vpW, vpH,
         aRx, aRy, a.r, a.g, a.b, a.a * aAlphaScale,
         bRx, bRy, b.r, b.g, b.b, b.a * bAlphaScale,
         bLx, bLy, b.r, b.g, b.b, b.a * bAlphaScale);
}

static void strokePolyline(const StrokePoint *pts, U32 count, bool closed,
      F32 halfWidth, F32 fringe, F32 vpX, F32 vpY, F32 vpW, F32 vpH,
      std::vector<F32> &pos, std::vector<F32> &col)
{
   if(count < 2 || halfWidth <= 0.0f)
      return;

   U32 segCount = closed ? count : count - 1;
   F32 outer = halfWidth + fringe;

   for(U32 s = 0; s < segCount; s++)
   {
      U32 i0 = s;
      U32 i1 = closed ? (s + 1) % count : s + 1;
      const StrokePoint &a = pts[i0];
      const StrokePoint &b = pts[i1];
      F32 dx = b.x - a.x;
      F32 dy = b.y - a.y;
      if(dx * dx + dy * dy < 1.0e-8f)
         continue;

      // Interior corners of a strip or loop are mitered. Open ends stay butt-capped,
      // matching the desktop GL line rasterizer.
      F32 aox, aoy, box, boy;
      if(closed || i0 > 0)
         jointOffset(pts, count, i0, closed, halfWidth, aox, aoy);
      else
      {
         F32 nx, ny;
         segmentNormal(a, b, nx, ny);
         aox = nx * halfWidth;
         aoy = ny * halfWidth;
      }

      if(closed || i1 + 1 < count)
         jointOffset(pts, count, i1, closed, halfWidth, box, boy);
      else
      {
         F32 nx, ny;
         segmentNormal(a, b, nx, ny);
         box = nx * halfWidth;
         boy = ny * halfWidth;
      }

      appendBand(pos, col, vpX, vpY, vpW, vpH, a, b,
            a.x + aox, a.y + aoy, a.x - aox, a.y - aoy, 1.0f,
            b.x + box, b.y + boy, b.x - box, b.y - boy, 1.0f);

      if(fringe <= 0.0f)
         continue;

      // One-pixel fringe, transparent on the outside, so the stroke matches
      // desktop GL_LINE_SMOOTH instead of a hard triangle edge.
      F32 scale = outer / halfWidth;
      F32 aOx = aox * scale, aOy = aoy * scale;
      F32 bOx = box * scale, bOy = boy * scale;

      appendTriangle(pos, col, vpX, vpY, vpW, vpH,
            a.x + aOx, a.y + aOy, a.r, a.g, a.b, 0.0f,
            a.x + aox, a.y + aoy, a.r, a.g, a.b, a.a,
            b.x + bOx, b.y + bOy, b.r, b.g, b.b, 0.0f);
      appendTriangle(pos, col, vpX, vpY, vpW, vpH,
            a.x + aox, a.y + aoy, a.r, a.g, a.b, a.a,
            b.x + box, b.y + boy, b.r, b.g, b.b, b.a,
            b.x + bOx, b.y + bOy, b.r, b.g, b.b, 0.0f);

      appendTriangle(pos, col, vpX, vpY, vpW, vpH,
            a.x - aox, a.y - aoy, a.r, a.g, a.b, a.a,
            a.x - aOx, a.y - aOy, a.r, a.g, a.b, 0.0f,
            b.x - box, b.y - boy, b.r, b.g, b.b, b.a);
      appendTriangle(pos, col, vpX, vpY, vpW, vpH,
            a.x - aOx, a.y - aOy, a.r, a.g, a.b, 0.0f,
            b.x - bOx, b.y - bOy, b.r, b.g, b.b, 0.0f,
            b.x - box, b.y - boy, b.r, b.g, b.b, b.a);
   }
}

} // namespace

bool GL2Renderer::renderExpandedLines(const F32 verts[], const F32 colors[], U32 vertCount, RenderType type,
      U32 start, U32 stride, U32 vertDimension, bool solidColor)
{
   if(!isLineRenderType(type) || vertCount < 2 || vertDimension < 2)
      return false;

   Point vpPos = getViewportPos();
   Point vpSize = getViewportSize();
   if(vpSize.x < 1.0f || vpSize.y < 1.0f)
      return false;

   F32 dpr = strokePixelRatio();
   // Desktop strokes are in window pixels. The web drawable is CSS * DPR, so
   // scale the requested width to keep a 2px stroke two CSS pixels wide.
   // Letterbox scaling does not change this, matching desktop glLineWidth.
   F32 widthPx = mLineWidth * dpr;
   if(widthPx < 0.5f)
      widthPx = 0.5f;
   // A 2px quad plus an outer fringe rasterizes heavier than desktop
   // GL_LINE_SMOOTH, whose coverage stays near the nominal width. Keep the
   // opaque core inside that width and fade across the last half pixel.
   F32 fringe = mLineSmoothing ? 0.65f * dpr : 0.0f;
   F32 halfWidth = widthPx * 0.5f;
   if(mLineSmoothing && halfWidth > fringe)
      halfWidth -= 0.35f * dpr;

   U32 vertStride = sizeof(F32) * vertDimension;
   if(stride > vertStride)
      vertStride = stride;
   U32 colorStride = sizeof(F32) * 4;
   if(stride > colorStride)
      colorStride = stride;

   const U8 *vertBase = (const U8 *)verts + start * vertStride;
   const U8 *colorBase = colors ? (const U8 *)colors + start * colorStride : NULL;

   Matrix4 mvp = mProjectionMatrixStack.top() * mModelViewMatrixStack.top();

   static std::vector<StrokePoint> points;
   static std::vector<F32> positions;
   static std::vector<F32> packedColors;
   points.clear();
   positions.clear();
   packedColors.clear();
   points.resize(vertCount);

   for(U32 i = 0; i < vertCount; i++)
   {
      const F32 *v = (const F32 *)(vertBase + i * vertStride);
      projectToScreen(mvp, v[0], v[1], vpPos.x, vpPos.y, vpSize.x, vpSize.y, points[i].x, points[i].y);
      if(solidColor || colorBase == NULL)
      {
         points[i].r = mColor.r;
         points[i].g = mColor.g;
         points[i].b = mColor.b;
         points[i].a = mAlpha;
      }
      else
      {
         const F32 *c = (const F32 *)(colorBase + i * colorStride);
         points[i].r = c[0];
         points[i].g = c[1];
         points[i].b = c[2];
         points[i].a = c[3];
      }
   }

   if(type == RenderType::Lines)
   {
      for(U32 i = 0; i + 1 < vertCount; i += 2)
         strokePolyline(&points[i], 2, false, halfWidth, fringe,
               vpPos.x, vpPos.y, vpSize.x, vpSize.y, positions, packedColors);
   }
   else
   {
      strokePolyline(&points[0], vertCount, type == RenderType::LineLoop, halfWidth, fringe,
            vpPos.x, vpPos.y, vpSize.x, vpSize.y, positions, packedColors);
   }

   if(positions.empty())
      return true;

   useShader(mDynamicShader);
   disableUnusedAttribs(mDynamicShader);

   Matrix4 identity;
   mDynamicShader.setMVP(identity);
   mDynamicShader.setPointSize(mPointSize);
   mDynamicShader.setTime(static_cast<GLuint>(SDL_GetTicks()));

   GLint vertexPositionAttrib = mDynamicShader.getAttributeLocation(AttributeName::VertexPosition);
   GLint colorAttrib = mDynamicShader.getAttributeLocation(AttributeName::VertexColor);

   mPositionBuffer.bind();
   std::size_t positionOffset = mPositionBuffer.insertData(&positions[0], (U32)(positions.size() * sizeof(F32)));
   glVertexAttribPointer(vertexPositionAttrib, 2, GL_FLOAT, GL_FALSE, 0, (void *)positionOffset);

   mColorBuffer.bind();
   std::size_t colorOffset = mColorBuffer.insertData(&packedColors[0], (U32)(packedColors.size() * sizeof(F32)));
   glVertexAttribPointer(colorAttrib, 4, GL_FLOAT, GL_FALSE, 0, (void *)colorOffset);

   glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(positions.size() / 2));
   return true;
}
#endif

// Uses static shader
template<typename T>
void GL2Renderer::renderGenericVertexArray(DataType dataType, const T verts[], U32 vertCount, RenderType type,
	U32 start, U32 stride, U32 vertDimension)
{
#ifdef __EMSCRIPTEN__
   if(isLineRenderType(type))
   {
      U32 vertStride = sizeof(T) * vertDimension;
      if(stride > vertStride)
         vertStride = stride;

      static std::vector<F32> floatVerts;
      floatVerts.resize(vertCount * vertDimension);
      const U8 *base = (const U8 *)verts + start * vertStride;
      for(U32 i = 0; i < vertCount; i++)
      {
         const T *src = (const T *)(base + i * vertStride);
         for(U32 c = 0; c < vertDimension; c++)
            floatVerts[i * vertDimension + c] = (F32)src[c];
      }

      if(renderExpandedLines(&floatVerts[0], NULL, vertCount, type, 0, 0, vertDimension, true))
         return;
   }
#endif

   useShader(mStaticShader);
#ifdef __EMSCRIPTEN__
   disableUnusedAttribs(mStaticShader);
#endif

	Matrix4 MVP = mProjectionMatrixStack.top() * mModelViewMatrixStack.top();
   mStaticShader.setMVP(MVP);
   mStaticShader.setColor(mColor, mAlpha);
   mStaticShader.setPointSize(mPointSize);
   mStaticShader.setTime(static_cast<GLuint>(SDL_GetTicks())); // Give time, it's always useful!

	// Get the position attribute location in the shader
	GLint attribLocation = mStaticShader.getAttributeLocation(AttributeName::VertexPosition);

	// Give position data to the shader, and deal with stride
   // Positions
   U32 bytesPerCoord = sizeof(T) * vertDimension;
   if(stride > bytesPerCoord) // Should never be less than
      bytesPerCoord = stride;

   mPositionBuffer.bind();
   std::size_t positionOffset = mPositionBuffer.insertData((U8 *)verts + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		attribLocation,	       // Attribute index
		vertDimension,				 // Number of values per vertex
		getGLDataType(dataType), // Data type
		GL_FALSE,			       // Normalized?
		stride,				       // Stride
		(void *)positionOffset	 // Array buffer offset
	);

	// Draw!
	glDrawArrays(getGLRenderType(type), 0, vertCount);
}

void GL2Renderer::setColor(F32 r, F32 g, F32 b, F32 alpha)
{
	mColor = Color(r, g, b);
	mAlpha = alpha;
}

void GL2Renderer::setPointSize(F32 size)
{
   mPointSize = size;

#ifndef BF_USE_GLES
   // GL2 does not support vertex shader gl_PointSize, while GLES2 does not support glPointSize().
   glPointSize(size);
#endif
}

void GL2Renderer::scale(F32 x, F32 y, F32 z)
{
	// Choose correct stack
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	Matrix4 newMatrix = stack.top().scale(x, y, z);
	stack.pop();
	stack.push(newMatrix);
}

void GL2Renderer::translate(F32 x, F32 y, F32 z)
{
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	Matrix4 newMatrix = stack.top().translate(x, y, z);
	stack.pop();
	stack.push(newMatrix);
}

void GL2Renderer::rotate(F32 degAngle, F32 x, F32 y, F32 z)
{
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;

	Matrix4 newMatrix = stack.top().rotate(degreesToRadians(degAngle), x, y, z);
	stack.pop();
	stack.push(newMatrix);
}

void GL2Renderer::setMatrixMode(MatrixType type)
{
	mMatrixMode = type;
}

void GL2Renderer::getMatrix(MatrixType type, F32 *matrix)
{
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	const F32 *sourceMatrix = stack.top().getData();

	for(int i = 0; i < 16; ++i)
		matrix[i] = sourceMatrix[i];
}

void GL2Renderer::pushMatrix()
{
	// Duplicate the top matrix on top of the stack
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	stack.push(stack.top());
}

void GL2Renderer::popMatrix()
{
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	stack.pop();
}

// m is column-major
void GL2Renderer::loadMatrix(const F32 *m)
{
	// Replace top matrix
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	stack.pop();
	stack.push(Matrix4(m));
}

// Results in loss of precision!
void GL2Renderer::loadMatrix(const F64 *m)
{
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	stack.pop();
	stack.push(Matrix4(m));
}

void GL2Renderer::loadIdentity()
{
	// Replace the top matrix with an identity matrix
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	stack.pop();
	stack.push(Matrix4());
}

void GL2Renderer::projectOrtho(F32 left, F32 right, F32 bottom, F32 top, F32 nearZ, F32 farZ)
{
	// Multiply the top matrix with an ortho matrix
   MatrixStack &stack = (mMatrixMode == MatrixType::ModelView) ? mModelViewMatrixStack : mProjectionMatrixStack;
	Matrix4 topMatrix = stack.top();
	Matrix4 ortho = Matrix4::getOrthoProjection(left, right, bottom, top, nearZ, farZ);

	stack.pop();
	stack.push(ortho * topMatrix);
}


void GL2Renderer::renderVertexArray(const S8 verts[], U32 vertCount, RenderType type,
   U32 start, U32 stride, U32 vertDimension)
{
	renderGenericVertexArray(DataType::Byte, verts, vertCount, type, start, stride, vertDimension);
}

void GL2Renderer::renderVertexArray(const S16 verts[], U32 vertCount, RenderType type,
   U32 start, U32 stride, U32 vertDimension)
{
	renderGenericVertexArray(DataType::Short, verts, vertCount, type, start, stride, vertDimension);
}

void GL2Renderer::renderVertexArray(const F32 verts[], U32 vertCount, RenderType type,
   U32 start, U32 stride, U32 vertDimension)
{
	renderGenericVertexArray(DataType::Float, verts, vertCount, type, start, stride, vertDimension);
}

void GL2Renderer::renderColored(const F32 verts[], const F32 colors[], U32 vertCount,
   RenderType type, U32 start, U32 stride, U32 vertDimension)
{
#ifdef __EMSCRIPTEN__
   if(renderExpandedLines(verts, colors, vertCount, type, start, stride, vertDimension, false))
      return;
#endif

   useShader(mDynamicShader);
#ifdef __EMSCRIPTEN__
   disableUnusedAttribs(mDynamicShader);
#endif

	Matrix4 MVP = mProjectionMatrixStack.top() * mModelViewMatrixStack.top();
   mDynamicShader.setMVP(MVP);
   mDynamicShader.setPointSize(mPointSize);
   mDynamicShader.setTime(static_cast<GLuint>(SDL_GetTicks()));

	// Attribute locations
	GLint vertexPositionAttrib = mDynamicShader.getAttributeLocation(AttributeName::VertexPosition);
	GLint colorAttrib = mDynamicShader.getAttributeLocation(AttributeName::VertexColor);

	// Positions
	U32 bytesPerCoord = sizeof(F32) * vertDimension;
   if(stride > bytesPerCoord) // Should never be less than
      bytesPerCoord = stride;

   mPositionBuffer.bind();
   std::size_t positionOffset = mPositionBuffer.insertData((U8 *)verts + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		vertexPositionAttrib,  // Attribute index
		vertDimension,			  // Number of values per vertex
		GL_FLOAT,			     // Data type
		GL_FALSE,			     // Normalized?
		stride,				     // Stride
		(void *)positionOffset // Array buffer offset
	);

	// Colors
	bytesPerCoord = sizeof(F32) * 4;
   if(stride > bytesPerCoord) // Should never be less than
      bytesPerCoord = stride;

   mColorBuffer.bind();
   std::size_t colorOffset = mColorBuffer.insertData((U8 *)colors + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		colorAttrib,          // Attribute index
		4,				          // Number of values per color
		GL_FLOAT,				 // Data type
		GL_FALSE,				 // Normalized?
		stride,					 // Stride
		(void *)colorOffset	 // Array buffer offset
	);

	// Draw!
	glDrawArrays(getGLRenderType(type), 0, vertCount);
}

void GL2Renderer::renderTextured(const F32 verts[], const F32 UVs[], U32 vertCount,
   RenderType type, U32 start, U32 stride, U32 vertDimension)
{
   useShader(mTexturedShader);
#ifdef __EMSCRIPTEN__
   disableUnusedAttribs(mTexturedShader);
#endif

	Matrix4 MVP = mProjectionMatrixStack.top() * mModelViewMatrixStack.top();
   mTexturedShader.setMVP(MVP);
   mTexturedShader.setTextureSampler(0); // Default texture unit
   mTexturedShader.setTime(static_cast<GLuint>(SDL_GetTicks()));

	// Attribute locations
	GLint vertexPositionAttrib = mTexturedShader.getAttributeLocation(AttributeName::VertexPosition);
	GLint UVAttrib = mTexturedShader.getAttributeLocation(AttributeName::VertexUV);

   // Positions
   U32 bytesPerCoord = sizeof(F32) * vertDimension;
   if(stride > bytesPerCoord)
      bytesPerCoord = stride;

   mPositionBuffer.bind();
   std::size_t positionOffset = mPositionBuffer.insertData((U8 *)verts + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		vertexPositionAttrib,  // Attribute index
		vertDimension,			  // Number of values per vertex
		GL_FLOAT,			     // Data type
		GL_FALSE,			     // Normalized?
		stride,				     // Stride
		(void *)positionOffset // Array buffer offset
	);

	// UV-coords
   bytesPerCoord = sizeof(F32) * 2;
   if(stride > bytesPerCoord)
      bytesPerCoord = stride;

   mUVBuffer.bind();
   std::size_t UVOffset = mUVBuffer.insertData((U8 *)UVs + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		UVAttrib,			    // Attribute index
		2,				          // Number of values per coord
		GL_FLOAT,			    // Data type
		GL_FALSE,			    // Normalized?
		stride,				    // Stride
		(void *)UVOffset	    // Array buffer offset
	);

	// Draw!
	glDrawArrays(getGLRenderType(type), 0, vertCount);
}

// Render a texture colored by the current color:
void GL2Renderer::renderColoredTexture(const F32 verts[], const F32 UVs[], U32 vertCount,
   RenderType type, U32 start, U32 stride, U32 vertDimension, bool isAlphaTexture)
{
   useShader(mColoredTextureShader);
#ifdef __EMSCRIPTEN__
   disableUnusedAttribs(mColoredTextureShader);
#endif

	// Uniforms
	Matrix4 MVP = mProjectionMatrixStack.top() * mModelViewMatrixStack.top();
   mColoredTextureShader.setMVP(MVP);
   mColoredTextureShader.setColor(mColor, mAlpha);
   mColoredTextureShader.setIsAlphaTexture(isAlphaTexture);
   mColoredTextureShader.setTextureSampler(0); // Default texture unit
   mColoredTextureShader.setTime(static_cast<GLuint>(SDL_GetTicks()));

	// Attribute locations
	GLint vertexPositionAttrib = mColoredTextureShader.getAttributeLocation(AttributeName::VertexPosition);
	GLint UVAttrib = mColoredTextureShader.getAttributeLocation(AttributeName::VertexUV);

	// Positions
   U32 bytesPerCoord = sizeof(F32) * vertDimension;
   if(stride > bytesPerCoord)
      bytesPerCoord = stride;

   mPositionBuffer.bind();
   std::size_t positionOffset = mPositionBuffer.insertData((U8*)verts + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		vertexPositionAttrib,  // Attribute index
		vertDimension,			  // Number of values per vertex
		GL_FLOAT,			     // Data type
		GL_FALSE,			     // Normalized?
		stride,				     // Stride
		(void *)positionOffset // Array buffer offset
	);

   // UV-coords
   bytesPerCoord = sizeof(F32) * 2;
   if(stride > bytesPerCoord)
      bytesPerCoord = stride;

   mUVBuffer.bind();
   std::size_t UVOffset = mUVBuffer.insertData((U8 *)UVs + (start * bytesPerCoord), bytesPerCoord * vertCount);

	glVertexAttribPointer(
		UVAttrib,			    // Attribute index
		2,				          // Number of values per coord
		GL_FLOAT,			    // Data type
		GL_FALSE,			    // Normalized?
		stride,				    // Stride
		(void *)UVOffset		 // Array buffer offset
	);

	// Draw!
	glDrawArrays(getGLRenderType(type), 0, vertCount);
}

}

#endif // BF_USE_LEGACY_GL
