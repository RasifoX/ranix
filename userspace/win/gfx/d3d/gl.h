/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gl.h: the OpenGL functions that the Direct3D module calls, and what the
 * driver can do. Core profile, 4.3 at least; everything is loaded through EGL.
 */
#ifndef RANIX_WIN_D3D_GL_H
#define RANIX_WIN_D3D_GL_H

#include <GL/glcorearb.h>

namespace rxd3d {

// functions of 4.3 to 4.5; Mesa has direct state access in every core context
#define GL_FUNCTIONS(F) \
	F(BINDBUFFER, BindBuffer) F(BINDBUFFERBASE, BindBufferBase) F(BINDBUFFERRANGE, BindBufferRange) F(CREATEBUFFERS, CreateBuffers) F(DELETEBUFFERS, DeleteBuffers) \
	F(NAMEDBUFFERDATA, NamedBufferData) F(NAMEDBUFFERSUBDATA, NamedBufferSubData) F(MAPNAMEDBUFFERRANGE, MapNamedBufferRange) F(UNMAPNAMEDBUFFER, UnmapNamedBuffer) \
	F(COPYNAMEDBUFFERSUBDATA, CopyNamedBufferSubData) F(CLEARNAMEDBUFFERSUBDATA, ClearNamedBufferSubData) F(GETNAMEDBUFFERSUBDATA, GetNamedBufferSubData) \
	F(GENTEXTURES, GenTextures) F(CREATETEXTURES, CreateTextures) F(DELETETEXTURES, DeleteTextures) F(TEXTUREVIEW, TextureView) F(BINDTEXTUREUNIT, BindTextureUnit) \
	F(TEXTURESTORAGE1D, TextureStorage1D) F(TEXTURESTORAGE2D, TextureStorage2D) F(TEXTURESTORAGE3D, TextureStorage3D) \
	F(TEXTURESTORAGE2DMULTISAMPLE, TextureStorage2DMultisample) F(TEXTURESTORAGE3DMULTISAMPLE, TextureStorage3DMultisample) \
	F(TEXTURESUBIMAGE1D, TextureSubImage1D) F(TEXTURESUBIMAGE2D, TextureSubImage2D) F(TEXTURESUBIMAGE3D, TextureSubImage3D) \
	F(COMPRESSEDTEXTURESUBIMAGE2D, CompressedTextureSubImage2D) F(COMPRESSEDTEXTURESUBIMAGE3D, CompressedTextureSubImage3D) \
	F(GETTEXTURESUBIMAGE, GetTextureSubImage) F(GETCOMPRESSEDTEXTURESUBIMAGE, GetCompressedTextureSubImage) \
	F(TEXTUREPARAMETERI, TextureParameteri) F(TEXTUREPARAMETERF, TextureParameterf) F(TEXTUREPARAMETERIV, TextureParameteriv) F(TEXTUREBUFFERRANGE, TextureBufferRange) \
	F(GENERATETEXTUREMIPMAP, GenerateTextureMipmap) F(COPYIMAGESUBDATA, CopyImageSubData) F(BINDIMAGETEXTURE, BindImageTexture) F(PIXELSTOREI, PixelStorei) \
	F(CREATESAMPLERS, CreateSamplers) F(DELETESAMPLERS, DeleteSamplers) F(SAMPLERPARAMETERI, SamplerParameteri) F(SAMPLERPARAMETERF, SamplerParameterf) \
	F(SAMPLERPARAMETERFV, SamplerParameterfv) F(BINDSAMPLER, BindSampler) \
	F(CREATEFRAMEBUFFERS, CreateFramebuffers) F(DELETEFRAMEBUFFERS, DeleteFramebuffers) F(BINDFRAMEBUFFER, BindFramebuffer) F(NAMEDFRAMEBUFFERTEXTURE, NamedFramebufferTexture) \
	F(NAMEDFRAMEBUFFERTEXTURELAYER, NamedFramebufferTextureLayer) F(NAMEDFRAMEBUFFERDRAWBUFFERS, NamedFramebufferDrawBuffers) F(NAMEDFRAMEBUFFERREADBUFFER, NamedFramebufferReadBuffer) \
	F(NAMEDFRAMEBUFFERPARAMETERI, NamedFramebufferParameteri) F(CHECKNAMEDFRAMEBUFFERSTATUS, CheckNamedFramebufferStatus) F(BLITNAMEDFRAMEBUFFER, BlitNamedFramebuffer) \
	F(CLEARNAMEDFRAMEBUFFERFV, ClearNamedFramebufferfv) F(CLEARNAMEDFRAMEBUFFERIV, ClearNamedFramebufferiv) F(CLEARNAMEDFRAMEBUFFERUIV, ClearNamedFramebufferuiv) \
	F(CLEARNAMEDFRAMEBUFFERFI, ClearNamedFramebufferfi) F(NAMEDFRAMEBUFFERDRAWBUFFER, NamedFramebufferDrawBuffer) \
	F(CREATEVERTEXARRAYS, CreateVertexArrays) F(DELETEVERTEXARRAYS, DeleteVertexArrays) F(BINDVERTEXARRAY, BindVertexArray) F(ENABLEVERTEXARRAYATTRIB, EnableVertexArrayAttrib) \
	F(VERTEXARRAYATTRIBFORMAT, VertexArrayAttribFormat) F(VERTEXARRAYATTRIBIFORMAT, VertexArrayAttribIFormat) F(VERTEXARRAYATTRIBBINDING, VertexArrayAttribBinding) \
	F(VERTEXARRAYVERTEXBUFFER, VertexArrayVertexBuffer) F(VERTEXARRAYBINDINGDIVISOR, VertexArrayBindingDivisor) F(VERTEXARRAYELEMENTBUFFER, VertexArrayElementBuffer) \
	F(CREATESHADERPROGRAMV, CreateShaderProgramv) F(DELETEPROGRAM, DeleteProgram) F(GETPROGRAMIV, GetProgramiv) F(GETPROGRAMINFOLOG, GetProgramInfoLog) \
	F(PROGRAMUNIFORM1I, ProgramUniform1i) F(PROGRAMUNIFORM1UIV, ProgramUniform1uiv) F(CREATEPROGRAMPIPELINES, CreateProgramPipelines) F(DELETEPROGRAMPIPELINES, DeleteProgramPipelines) \
	F(USEPROGRAMSTAGES, UseProgramStages) F(BINDPROGRAMPIPELINE, BindProgramPipeline) F(PATCHPARAMETERI, PatchParameteri) \
	F(ENABLE, Enable) F(DISABLE, Disable) F(ENABLEI, Enablei) F(DISABLEI, Disablei) F(BLENDFUNCSEPARATEI, BlendFuncSeparatei) F(BLENDEQUATIONSEPARATEI, BlendEquationSeparatei) \
	F(BLENDCOLOR, BlendColor) F(COLORMASKI, ColorMaski) F(DEPTHFUNC, DepthFunc) F(DEPTHMASK, DepthMask) F(STENCILFUNCSEPARATE, StencilFuncSeparate) F(STENCILOPSEPARATE, StencilOpSeparate) \
	F(STENCILMASK, StencilMask) F(FRONTFACE, FrontFace) F(CULLFACE, CullFace) F(POLYGONMODE, PolygonMode) F(POLYGONOFFSET, PolygonOffset) F(VIEWPORTARRAYV, ViewportArrayv) \
	F(DEPTHRANGEARRAYV, DepthRangeArrayv) F(SCISSORARRAYV, ScissorArrayv) F(SAMPLEMASKI, SampleMaski) F(PROVOKINGVERTEX, ProvokingVertex) F(LOGICOP, LogicOp) \
	F(MINSAMPLESHADING, MinSampleShading) \
	F(DRAWARRAYSINSTANCEDBASEINSTANCE, DrawArraysInstancedBaseInstance) F(DRAWELEMENTSINSTANCEDBASEVERTEXBASEINSTANCE, DrawElementsInstancedBaseVertexBaseInstance) \
	F(DRAWARRAYS, DrawArrays) F(DRAWELEMENTSBASEVERTEX, DrawElementsBaseVertex) F(DRAWARRAYSINDIRECT, DrawArraysIndirect) F(DRAWELEMENTSINDIRECT, DrawElementsIndirect) \
	F(DISPATCHCOMPUTE, DispatchCompute) F(DISPATCHCOMPUTEINDIRECT, DispatchComputeIndirect) F(MEMORYBARRIER, MemoryBarrier) \
	F(CREATETRANSFORMFEEDBACKS, CreateTransformFeedbacks) F(DELETETRANSFORMFEEDBACKS, DeleteTransformFeedbacks) F(BINDTRANSFORMFEEDBACK, BindTransformFeedback) \
	F(TRANSFORMFEEDBACKBUFFERRANGE, TransformFeedbackBufferRange) F(BEGINTRANSFORMFEEDBACK, BeginTransformFeedback) F(ENDTRANSFORMFEEDBACK, EndTransformFeedback) \
	F(PAUSETRANSFORMFEEDBACK, PauseTransformFeedback) F(RESUMETRANSFORMFEEDBACK, ResumeTransformFeedback) F(DRAWTRANSFORMFEEDBACK, DrawTransformFeedback) \
	F(GENQUERIES, GenQueries) F(DELETEQUERIES, DeleteQueries) F(BEGINQUERY, BeginQuery) F(ENDQUERY, EndQuery) F(BEGINQUERYINDEXED, BeginQueryIndexed) F(ENDQUERYINDEXED, EndQueryIndexed) \
	F(QUERYCOUNTER, QueryCounter) F(GETQUERYOBJECTUIV, GetQueryObjectuiv) F(GETQUERYOBJECTUI64V, GetQueryObjectui64v) \
	F(FENCESYNC, FenceSync) F(CLIENTWAITSYNC, ClientWaitSync) F(DELETESYNC, DeleteSync) F(FLUSH, Flush) F(FINISH, Finish) \
	F(GETINTEGERV, GetIntegerv) F(GETINTEGER64V, GetInteger64v) F(GETSTRING, GetString) F(GETSTRINGI, GetStringi) F(GETERROR, GetError)

// functions that may be missing
#define GL_OPTIONAL(F) \
	F(NAMEDBUFFERSTORAGE, NamedBufferStorage) F(CLEARTEXIMAGE, ClearTexImage) F(CLEARTEXSUBIMAGE, ClearTexSubImage) F(CLIPCONTROL, ClipControl) F(POLYGONOFFSETCLAMP, PolygonOffsetClamp) \
	F(DEBUGMESSAGECALLBACK, DebugMessageCallback) F(DEBUGMESSAGECONTROL, DebugMessageControl)

struct Functions {
#define F(type, name) PFNGL##type##PROC name;
	GL_FUNCTIONS(F)
	GL_OPTIONAL(F)
#undef F
};
extern Functions gl;

struct Caps {
	int version;			// 45 for 4.5
	bool storage;			// buffers can stay mapped while they are used
	bool clampedoffset;		// a depth bias has a limit
	bool shadowlod, demote, viewportlayer, stencilexport, formatless;	// see Dialect in glsl.h
	bool s3tc, bptc, anisotropic, minmax, parallel, statistics, overflow, inverted, logicop;
	bool software;			// the processor draws
	int samples;			// most samples of a color texture
	int uniformalign, storagealign, texelalign;	// offsets of buffer views
	int attributes, texturesize, volumesize, layers;
	char renderer[128], vendor[64], driver[128];
	uint64_t memory;		// of the card, 0: unknown
};

// both need a current context. false: the driver is too old, *why says what is missing
bool LoadGl(const char **why);
void ReadCaps(Caps *);

// in EXT_texture_compression_s3tc and its like, not in glcorearb.h
enum : unsigned {
	GL_BC1 = 0x83F1, GL_BC2 = 0x83F2, GL_BC3 = 0x83F3, GL_BC1_SRGB = 0x8C4D, GL_BC2_SRGB = 0x8C4E, GL_BC3_SRGB = 0x8C4F,
};

}

#endif
