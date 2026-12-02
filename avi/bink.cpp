//====== Copyright 1996-2006, Valve Corporation, All rights reserved. =======
//
// Purpose: Bink video playback
//
//=============================================================================

#if !defined( _GAMECONSOLE ) || defined( BINK_ENABLED_FOR_CONSOLE )

#include "avi/ibik.h"
#include "binkdec_interface.h"
#include "filesystem.h"
#include "tier1/strtools.h"
#include "tier1/utllinkedlist.h"
#include "tier1/utlbuffer.h"
#include "tier1/utlvector.h"
#include "tier1/keyvalues.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/materialsystemutil.h"
#include "materialsystem/itexture.h"
#include "callqueue.h"
#include "vtf/vtf.h"
#include "pixelwriter.h"
#include "tier3/tier3.h"

#if defined( WIN32 ) && !defined( _X360 )
#pragma warning( disable : 4201 )
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#pragma warning( default : 4201 )
#endif

// NOTE: This has to be the last file included!
#include "tier0/memdbgon.h"

#if defined( PLATFORM_X360 )
	#define BINK_SHADER_IMAGE_FORMAT IMAGE_FORMAT_LINEAR_I8
#else
	#define BINK_SHADER_IMAGE_FORMAT IMAGE_FORMAT_I8
#endif

ConVar bink_mat_queue_mode( "bink_mat_queue_mode", "1", 0, "Update bink on mat queue thread if mat_queue_mode is on (if turned off, always update bink on main thread; may cause stalls!)" );
ConVar bink_try_load_vmt( "bink_try_load_vmt", "0", 0, "Try and load a VMT with the same name as the BIK file to override settings" );
ConVar bink_use_preallocated_scratch_texture( "bink_use_preallocated_scratch_texture", "1", 0, "Use a pre-allocated VTF instead of creating a new one and deleting it for every texture update. Gameconsole only." );

// We don't support the alpha channel in bink files due to dx8. Can make it work if necessary.
//#define SUPPORT_BINK_ALPHA

class CBIKMaterial;

struct PrecachedMovie_t
{
	CUtlString	m_BaseName;
	CUtlBuffer	m_MemoryBuffer;
};

static const CUtlBuffer *Bik_GetPrecachedMovieBuffer( const char *pFileName );

static PathTypeFilter_t GetMoviePathFilter()
{
	static ConVarRef force_audio_english( "force_audio_english" );

#if defined( _GAMECONSOLE )
	if ( XBX_IsAudioLocalized() && force_audio_english.GetBool() )
	{
		return FILTER_CULLLOCALIZED_ANY;
	}
#else
	if ( force_audio_english.GetBool() )
	{
		return FILTER_CULLLOCALIZED_ANY;
	}
#endif

	// No movies exist inside of zips, all the movies are external
	return FILTER_CULLPACK;
}

//-----------------------------------------------------------------------------
// Custom I/O context for libbinkdec (supports memory buffers and buffered disk)
//-----------------------------------------------------------------------------
struct BinkIOContext_t
{
	enum { kReadCacheSize = 262144 }; // 256 KB read-ahead cache (BitReader reads 1 byte at a time)

	BinkIOContext_t()
		: m_pMemBase( NULL )
		, m_nMemSize( 0 )
		, m_nMemPos( 0 )
		, m_hFile( FILESYSTEM_INVALID_HANDLE )
		, m_pReadCache( NULL )
		, m_nFilePos( 0 )
		, m_nFileSize( 0 )
		, m_nCacheStart( -1 )
		, m_nCacheValid( 0 )
		, m_bError( false )
	{
	}

	~BinkIOContext_t()
	{
		Close();
	}

	void InitDiskFile( FileHandle_t hFile )
	{
		m_hFile = hFile;
		m_nFilePos = 0;
		m_nFileSize = ( hFile != FILESYSTEM_INVALID_HANDLE && g_pFullFileSystem ) ? (int64)g_pFullFileSystem->Size( hFile ) : 0;
		m_nCacheStart = -1;
		m_nCacheValid = 0;
		m_bError = false;
		if ( !m_pReadCache && hFile != FILESYSTEM_INVALID_HANDLE )
		{
			m_pReadCache = static_cast< uint8 * >( malloc( kReadCacheSize ) );
		}
	}

	void Close()
	{
		if ( m_hFile != FILESYSTEM_INVALID_HANDLE && g_pFullFileSystem )
		{
			g_pFullFileSystem->Close( m_hFile );
			m_hFile = FILESYSTEM_INVALID_HANDLE;
		}
		if ( m_pReadCache )
		{
			free( m_pReadCache );
			m_pReadCache = NULL;
		}
		m_pMemBase = NULL;
		m_nMemSize = 0;
		m_nMemPos = 0;
		m_nFilePos = 0;
		m_nFileSize = 0;
		m_nCacheStart = -1;
		m_nCacheValid = 0;
	}

	const uint8		*m_pMemBase;
	size_t			m_nMemSize;
	size_t			m_nMemPos;
	FileHandle_t	m_hFile;
	uint8			*m_pReadCache;
	int64			m_nFilePos;
	int64			m_nFileSize;
	int64			m_nCacheStart;
	uint32			m_nCacheValid;
	bool			m_bError;

	static bool BinkIO_Error( void *pUserData )
	{
		BinkIOContext_t *pCtx = static_cast< BinkIOContext_t * >( pUserData );
		return pCtx ? pCtx->m_bError : true;
	}

	static void BinkIO_Seek( int32_t offset, uint8_t seekDir, void *pUserData )
	{
		BinkIOContext_t *pCtx = static_cast< BinkIOContext_t * >( pUserData );
		if ( !pCtx )
			return;

		if ( pCtx->m_pMemBase )
		{
			int64 nNewPos = 0;
			if ( seekDir == 0 )			// kSeekStart
				nNewPos = (int64)offset;
			else if ( seekDir == 1 )	// kSeekCurrent
				nNewPos = (int64)pCtx->m_nMemPos + (int64)offset;
			else if ( seekDir == 2 )	// kSeekEnd
				nNewPos = (int64)pCtx->m_nMemSize + (int64)offset;
			else
			{
				pCtx->m_bError = true;
				return;
			}

			if ( nNewPos < 0 || (uint64)nNewPos > (uint64)pCtx->m_nMemSize )
			{
				pCtx->m_bError = true;
				return;
			}

			pCtx->m_nMemPos = (size_t)nNewPos;
			pCtx->m_bError = false;
			return;
		}

		if ( pCtx->m_hFile != FILESYSTEM_INVALID_HANDLE && g_pFullFileSystem )
		{
			int64 nNewPos = 0;
			if ( seekDir == 0 )
				nNewPos = (int64)offset;
			else if ( seekDir == 1 )
				nNewPos = pCtx->m_nFilePos + (int64)offset;
			else if ( seekDir == 2 )
				nNewPos = pCtx->m_nFileSize + (int64)offset;
			else
			{
				pCtx->m_bError = true;
				return;
			}

			if ( nNewPos < 0 || nNewPos > pCtx->m_nFileSize )
			{
				pCtx->m_bError = true;
				return;
			}

			pCtx->m_nFilePos = nNewPos;
			pCtx->m_bError = false;
		}
		else
		{
			pCtx->m_bError = true;
		}
	}

	static uint32_t BinkIO_Read( void *pDest, uint32_t nDestSize, void *pUserData )
	{
		BinkIOContext_t *pCtx = static_cast< BinkIOContext_t * >( pUserData );
		if ( !pCtx || !pDest || nDestSize == 0 )
			return 0;

		if ( pCtx->m_pMemBase )
		{
			if ( nDestSize == 1 && pCtx->m_nMemPos < pCtx->m_nMemSize )
			{
				*static_cast< uint8 * >( pDest ) = pCtx->m_pMemBase[ pCtx->m_nMemPos++ ];
				pCtx->m_bError = false;
				return 1;
			}

			size_t nAvail = ( pCtx->m_nMemPos < pCtx->m_nMemSize ) ? ( pCtx->m_nMemSize - pCtx->m_nMemPos ) : 0;
			uint32_t nToRead = ( nDestSize < nAvail ) ? nDestSize : (uint32_t)nAvail;
			if ( nToRead > 0 )
			{
				memcpy( pDest, pCtx->m_pMemBase + pCtx->m_nMemPos, nToRead );
				pCtx->m_nMemPos += nToRead;
			}
			pCtx->m_bError = ( nToRead < nDestSize );
			return nToRead;
		}

		if ( pCtx->m_hFile != FILESYSTEM_INVALID_HANDLE && g_pFullFileSystem )
		{
			// Fast path: serve directly out of our 256 KB read-ahead cache
			if ( pCtx->m_pReadCache &&
				 pCtx->m_nCacheStart >= 0 &&
				 pCtx->m_nFilePos >= pCtx->m_nCacheStart &&
				 pCtx->m_nFilePos + (int64)nDestSize <= pCtx->m_nCacheStart + (int64)pCtx->m_nCacheValid )
			{
				if ( nDestSize == 1 )
				{
					*static_cast< uint8 * >( pDest ) = pCtx->m_pReadCache[ pCtx->m_nFilePos - pCtx->m_nCacheStart ];
					pCtx->m_nFilePos++;
					pCtx->m_bError = false;
					return 1;
				}
				memcpy( pDest, pCtx->m_pReadCache + ( pCtx->m_nFilePos - pCtx->m_nCacheStart ), nDestSize );
				pCtx->m_nFilePos += nDestSize;
				pCtx->m_bError = false;
				return nDestSize;
			}

			if ( pCtx->m_pReadCache )
			{
				uint32_t nTotalRead = 0;
				uint8 *pOut = static_cast< uint8 * >( pDest );
				while ( nTotalRead < nDestSize )
				{
					if ( pCtx->m_nCacheStart < 0 ||
						 pCtx->m_nFilePos < pCtx->m_nCacheStart ||
						 pCtx->m_nFilePos >= pCtx->m_nCacheStart + (int64)pCtx->m_nCacheValid )
					{
						g_pFullFileSystem->Seek( pCtx->m_hFile, (int)pCtx->m_nFilePos, FILESYSTEM_SEEK_HEAD );
						int nFilled = g_pFullFileSystem->Read( pCtx->m_pReadCache, kReadCacheSize, pCtx->m_hFile );
						if ( nFilled <= 0 )
						{
							pCtx->m_nCacheStart = -1;
							pCtx->m_nCacheValid = 0;
							break;
						}
						pCtx->m_nCacheStart = pCtx->m_nFilePos;
						pCtx->m_nCacheValid = (uint32)nFilled;
					}

					uint32_t nAvail = (uint32_t)( ( pCtx->m_nCacheStart + (int64)pCtx->m_nCacheValid ) - pCtx->m_nFilePos );
					uint32_t nChunk = ( nDestSize - nTotalRead < nAvail ) ? ( nDestSize - nTotalRead ) : nAvail;
					memcpy( pOut + nTotalRead, pCtx->m_pReadCache + ( pCtx->m_nFilePos - pCtx->m_nCacheStart ), nChunk );
					pCtx->m_nFilePos += nChunk;
					nTotalRead += nChunk;
				}
				pCtx->m_bError = ( nTotalRead < nDestSize );
				return nTotalRead;
			}

			g_pFullFileSystem->Seek( pCtx->m_hFile, (int)pCtx->m_nFilePos, FILESYSTEM_SEEK_HEAD );
			int nRead = g_pFullFileSystem->Read( pDest, (int)nDestSize, pCtx->m_hFile );
			if ( nRead < 0 )
			{
				pCtx->m_bError = true;
				return 0;
			}
			pCtx->m_nFilePos += nRead;
			pCtx->m_bError = ( (uint32_t)nRead < nDestSize );
			return (uint32_t)nRead;
		}

		pCtx->m_bError = true;
		return 0;
	}
};

//-----------------------------------------------------------------------------
// Texture regenerators for Y, (A), Cr, Cb planes
//-----------------------------------------------------------------------------
class CBIKMaterialYTextureRegenerator : public ITextureRegenerator
{
public:
	void SetParentMaterial( CBIKMaterial *pBIKMaterial, int nWidth, int nHeight )
	{
		m_pBIKMaterial = pBIKMaterial;
		m_nSourceWidth = nWidth;
		m_nSourceHeight = nHeight;
	}

	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect );
	virtual void Release();

	virtual bool HasPreallocatedScratchTexture() const { return IsGameConsole() ? bink_use_preallocated_scratch_texture.GetBool() : false; }
	virtual IVTFTexture *GetPreallocatedScratchTexture();

private:
	CBIKMaterial	*m_pBIKMaterial;
	int				m_nSourceWidth;
	int				m_nSourceHeight;
};

#ifdef SUPPORT_BINK_ALPHA
class CBIKMaterialATextureRegenerator : public ITextureRegenerator
{
public:
	void SetParentMaterial( CBIKMaterial *pBIKMaterial, int nWidth, int nHeight )
	{
		m_pBIKMaterial = pBIKMaterial;
		m_nSourceWidth = nWidth;
		m_nSourceHeight = nHeight;
	}

	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect );
	virtual void Release();

	virtual bool HasPreallocatedScratchTexture() const { return IsGameConsole() ? bink_use_preallocated_scratch_texture.GetBool() : false; }
	virtual IVTFTexture *GetPreallocatedScratchTexture();

private:
	CBIKMaterial	*m_pBIKMaterial;
	int				m_nSourceWidth;
	int				m_nSourceHeight;
};
#endif

class CBIKMaterialCrTextureRegenerator : public ITextureRegenerator
{
public:
	void SetParentMaterial( CBIKMaterial *pBIKMaterial, int nWidth, int nHeight )
	{
		m_pBIKMaterial = pBIKMaterial;
		m_nSourceWidth = nWidth;
		m_nSourceHeight = nHeight;
	}

	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect );
	virtual void Release();

	virtual bool HasPreallocatedScratchTexture() const { return IsGameConsole() ? bink_use_preallocated_scratch_texture.GetBool() : false; }
	virtual IVTFTexture *GetPreallocatedScratchTexture();

private:
	CBIKMaterial	*m_pBIKMaterial;
	int				m_nSourceWidth;
	int				m_nSourceHeight;
};

class CBIKMaterialCbTextureRegenerator : public ITextureRegenerator
{
public:
	void SetParentMaterial( CBIKMaterial *pBIKMaterial, int nWidth, int nHeight )
	{
		m_pBIKMaterial = pBIKMaterial;
		m_nSourceWidth = nWidth;
		m_nSourceHeight = nHeight;
	}

	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect );
	virtual void Release();

	virtual bool HasPreallocatedScratchTexture() const { return IsGameConsole() ? bink_use_preallocated_scratch_texture.GetBool() : false; }
	virtual IVTFTexture *GetPreallocatedScratchTexture();

private:
	CBIKMaterial	*m_pBIKMaterial;
	int				m_nSourceWidth;
	int				m_nSourceHeight;
};

//-----------------------------------------------------------------------------
// Class used to associate BIK files with IMaterials
//-----------------------------------------------------------------------------
class CBIKMaterial
{
public:
	CBIKMaterial();

	bool Init( const char *pMaterialName, const char *pFileName, const char *pPathID, int flags );
	bool Shutdown();

	bool Update( void );
	bool ReadyForSwap();

	IMaterial *GetMaterial();
	void GetTexCoordRange( float *pMaxU, float *pMaxV );
	void GetFrameSize( int *pWidth, int *pHeight );

	int GetFrame( void );
	int GetFrameRate( void );
	int GetFrameCount( void );

	void SetFrame( float flFrame );
	void SetLooping( bool bLoops = true ) { m_bLoops = bLoops; }

	void Pause( void );
	void Unpause( void );

	bool IsVideoFinished();
	IVTFTexture *GetScratchVTFTexture() { return m_pScratchTexture; }

	void UpdateVolume();
	bool IsMovieResidentInMemory();

private:
	friend class CBIKMaterialYTextureRegenerator;
#ifdef SUPPORT_BINK_ALPHA
	friend class CBIKMaterialATextureRegenerator;
#endif
	friend class CBIKMaterialCrTextureRegenerator;
	friend class CBIKMaterialCbTextureRegenerator;

	void CreateProceduralTextures( const char *pTextureName );
	void DestroyProceduralTexture( CTextureReference &texture );
	void DestroyProceduralTextures();

	void CreateProceduralMaterial( const char *pMaterialName );
	void DestroyProceduralMaterial();

	void InitAudio();
	void DestroyAudio();
	void ResetAudio();
	void SubmitAudioFrame();

	void UpdateInternal();
	void UpdateCurrentFrameIndex();
	void SetFrameInternal( int nFrame );

	CMaterialReference	m_Material;
	CTextureReference	m_TextureY;
#ifdef SUPPORT_BINK_ALPHA
	CTextureReference	m_TextureA;
#endif
	CTextureReference	m_TextureCr;
	CTextureReference	m_TextureCb;

	bdec_decoder_t		*m_pDecoder;
	bdec_video_plane_t	m_Planes[4];	// [0]=Y, [1]=Cb(U), [2]=Cr(V), [3]=A
	BinkIOContext_t		m_IOContext;
	CUtlBuffer			m_OwnedPreloadBuffer;

	int					m_nFlags;
	bool				m_bResidentInMemory;
	bool				m_bHasAlpha;

	int					m_nBIKWidth;
	int					m_nBIKHeight;

	int					m_nFrameRate;
	int					m_nFrameCount;
	int					m_nCurrentFrame;
	int					m_nLastDecodedFrame;

	double				m_flFrameTime;
	double				m_flNextFrameTime;
	double				m_flPauseStartTime;
	bool				m_bStarted;
	bool				m_bPaused;
	bool				m_bLoops;
	bool				m_bShutdown;

	float				m_flVolume;

#if defined( WIN32 ) && !defined( _X360 )
	enum { NUM_AUDIO_BUFFERS = 16 };
	struct AudioSlot_t
	{
		WAVEHDR				m_Header;
		CUtlVector< int16 >	m_PcmData;
	};
	HWAVEOUT						m_hWaveOut;
	AudioSlot_t						m_AudioSlots[ NUM_AUDIO_BUFFERS ];
	int								m_nNextAudioSlot;
	CUtlVector< bdec_audio_info_t >	m_AudioTrackInfos;
	CUtlVector< float >				m_AudioMixBuffer;
#endif

	CBIKMaterialYTextureRegenerator m_YTextureRegenerator;
#ifdef SUPPORT_BINK_ALPHA
	CBIKMaterialATextureRegenerator m_ATextureRegenerator;
#endif
	CBIKMaterialCrTextureRegenerator m_CrTextureRegenerator;
	CBIKMaterialCbTextureRegenerator m_CbTextureRegenerator;

	IVTFTexture			*m_pScratchTexture;

	CThreadFastMutex	m_BinkUpdateMutex;
	CThreadFastMutex	m_BinkFrameCountMutex;
	int					m_nQueuedUpdateCount;
};

//-----------------------------------------------------------------------------
// Helper to copy a decoded plane into a procedural I8 VTF texture
//-----------------------------------------------------------------------------
static void CopyPlaneToVTF( IVTFTexture *pVTFTexture, const bdec_video_plane_t &plane, int nSourceWidth, int nSourceHeight, unsigned char ucFallbackFill )
{
	if ( ( pVTFTexture->FrameCount() > 1 ) || ( pVTFTexture->FaceCount() > 1 ) || ( pVTFTexture->MipCount() > 1 ) || ( pVTFTexture->Depth() > 1 ) )
	{
		memset( pVTFTexture->ImageData(), ucFallbackFill, pVTFTexture->ComputeTotalSize() );
		return;
	}

	Assert( pVTFTexture->Format() == BINK_SHADER_IMAGE_FORMAT );
	Assert( pVTFTexture->RowSizeInBytes( 0 ) == pVTFTexture->Width() );
	Assert( pVTFTexture->Width() >= nSourceWidth );
	Assert( pVTFTexture->Height() >= nSourceHeight );

	CPixelWriter pixelWriter;
	pixelWriter.SetPixelMemory( pVTFTexture->Format(), pVTFTexture->ImageData(), pVTFTexture->RowSizeInBytes( 0 ) );

	if ( !plane.data || plane.pitch == 0 )
	{
		for ( int y = 0; y < nSourceHeight; ++y )
		{
			pixelWriter.Seek( 0, y );
			memset( pixelWriter.GetCurrentPixel(), ucFallbackFill, nSourceWidth );
		}
		return;
	}

	int nCopyWidth = ( plane.width < (uint32_t)nSourceWidth ) ? (int)plane.width : nSourceWidth;
	int nCopyHeight = ( plane.height < (uint32_t)nSourceHeight ) ? (int)plane.height : nSourceHeight;

	const unsigned char *pSrc = plane.data;
	for ( int y = 0; y < nCopyHeight; ++y )
	{
		pixelWriter.Seek( 0, y );
		memcpy( pixelWriter.GetCurrentPixel(), pSrc, nCopyWidth );
		if ( nCopyWidth < nSourceWidth )
		{
			memset( pixelWriter.GetCurrentPixel() + nCopyWidth, ucFallbackFill, nSourceWidth - nCopyWidth );
		}
		pSrc += plane.pitch;
	}
	for ( int y = nCopyHeight; y < nSourceHeight; ++y )
	{
		pixelWriter.Seek( 0, y );
		memset( pixelWriter.GetCurrentPixel(), ucFallbackFill, nSourceWidth );
	}
}

//-----------------------------------------------------------------------------
// Y Plane Regenerator (m_Planes[0])
//-----------------------------------------------------------------------------
void CBIKMaterialYTextureRegenerator::RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect )
{
	CopyPlaneToVTF( pVTFTexture, m_pBIKMaterial->m_Planes[0], m_nSourceWidth, m_nSourceHeight, 0x10 );
}

IVTFTexture *CBIKMaterialYTextureRegenerator::GetPreallocatedScratchTexture()
{
	return m_pBIKMaterial->GetScratchVTFTexture();
}

void CBIKMaterialYTextureRegenerator::Release()
{
}

#ifdef SUPPORT_BINK_ALPHA
//-----------------------------------------------------------------------------
// Alpha Plane Regenerator (m_Planes[3])
//-----------------------------------------------------------------------------
void CBIKMaterialATextureRegenerator::RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect )
{
	CopyPlaneToVTF( pVTFTexture, m_pBIKMaterial->m_Planes[3], m_nSourceWidth, m_nSourceHeight, 0xFF );
}

IVTFTexture *CBIKMaterialATextureRegenerator::GetPreallocatedScratchTexture()
{
	return m_pBIKMaterial->GetScratchVTFTexture();
}

void CBIKMaterialATextureRegenerator::Release()
{
}
#endif

//-----------------------------------------------------------------------------
// Cr (V) Plane Regenerator (m_Planes[2])
// Note: libbinkdec outputs FFmpeg YUV420P order: [0]=Y, [1]=Cb(U), [2]=Cr(V), [3]=A
//-----------------------------------------------------------------------------
void CBIKMaterialCrTextureRegenerator::RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect )
{
	CopyPlaneToVTF( pVTFTexture, m_pBIKMaterial->m_Planes[2], m_nSourceWidth, m_nSourceHeight, 0x80 );
}

IVTFTexture *CBIKMaterialCrTextureRegenerator::GetPreallocatedScratchTexture()
{
	return m_pBIKMaterial->GetScratchVTFTexture();
}

void CBIKMaterialCrTextureRegenerator::Release()
{
}

//-----------------------------------------------------------------------------
// Cb (U) Plane Regenerator (m_Planes[1])
//-----------------------------------------------------------------------------
void CBIKMaterialCbTextureRegenerator::RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect )
{
	CopyPlaneToVTF( pVTFTexture, m_pBIKMaterial->m_Planes[1], m_nSourceWidth, m_nSourceHeight, 0x80 );
}

IVTFTexture *CBIKMaterialCbTextureRegenerator::GetPreallocatedScratchTexture()
{
	return m_pBIKMaterial->GetScratchVTFTexture();
}

void CBIKMaterialCbTextureRegenerator::Release()
{
}

//-----------------------------------------------------------------------------
// Constructor
//-----------------------------------------------------------------------------
CBIKMaterial::CBIKMaterial()
{
	m_pDecoder = NULL;
	Q_memset( m_Planes, 0, sizeof( m_Planes ) );
	m_nFlags = 0;
	m_bResidentInMemory = false;
	m_bHasAlpha = false;
	m_nBIKWidth = 0;
	m_nBIKHeight = 0;
	m_nFrameRate = 30;
	m_nFrameCount = 0;
	m_nCurrentFrame = 0;
	m_nLastDecodedFrame = -1;
	m_flFrameTime = 1.0 / 30.0;
	m_flNextFrameTime = 0.0;
	m_flPauseStartTime = 0.0;
	m_bStarted = false;
	m_bPaused = false;
	m_bLoops = false;
	m_bShutdown = false;
	m_flVolume = 1.0f;
	m_pScratchTexture = NULL;
	m_nQueuedUpdateCount = 0;
#if defined( WIN32 ) && !defined( _X360 )
	m_hWaveOut = NULL;
	m_nNextAudioSlot = 0;
	for ( int i = 0; i < NUM_AUDIO_BUFFERS; ++i )
	{
		Q_memset( &m_AudioSlots[i].m_Header, 0, sizeof( WAVEHDR ) );
	}
#endif
}

//-----------------------------------------------------------------------------
// Initializes the material
//-----------------------------------------------------------------------------
bool CBIKMaterial::Init( const char *pMaterialName, const char *pFileName, const char *pPathID, int flags )
{
	char pBIKFileName[ 512 ];
	char pFullBIKFileName[ 512 ];
	Q_snprintf( pBIKFileName, sizeof( pBIKFileName ), "%s", pFileName );
	Q_DefaultExtension( pBIKFileName, ".bik", sizeof( pBIKFileName ) );

	PathTypeQuery_t pathType;
	if ( !g_pFullFileSystem->RelativePathToFullPath( pBIKFileName, pPathID, pFullBIKFileName, sizeof( pFullBIKFileName ), GetMoviePathFilter(), &pathType ) )
	{
		Assert( 0 );
		return false;
	}

	m_nFlags = flags;
	m_bResidentInMemory = false;

	const CUtlBuffer *pPrecachedBuf = Bik_GetPrecachedMovieBuffer( pFullBIKFileName );
	if ( pPrecachedBuf && pPrecachedBuf->Base() )
	{
		m_IOContext.m_pMemBase = static_cast< const uint8 * >( pPrecachedBuf->Base() );
		m_IOContext.m_nMemSize = ( pPrecachedBuf->TellPut() > 0 ) ? (size_t)pPrecachedBuf->TellPut() : (size_t)pPrecachedBuf->Size();
		m_IOContext.m_nMemPos = 0;
		m_bResidentInMemory = true;
	}
	else if ( ( flags & BIK_PRELOAD ) != 0 )
	{
		if ( g_pFullFileSystem->ReadFile( pFullBIKFileName, NULL, m_OwnedPreloadBuffer ) )
		{
			m_IOContext.m_pMemBase = static_cast< const uint8 * >( m_OwnedPreloadBuffer.Base() );
			m_IOContext.m_nMemSize = ( m_OwnedPreloadBuffer.TellPut() > 0 ) ? (size_t)m_OwnedPreloadBuffer.TellPut() : (size_t)m_OwnedPreloadBuffer.Size();
			m_IOContext.m_nMemPos = 0;
			m_bResidentInMemory = true;
		}
	}

	if ( !m_IOContext.m_pMemBase )
	{
		FileHandle_t hFile = g_pFullFileSystem->Open( pFullBIKFileName, "rb" );
		if ( hFile == FILESYSTEM_INVALID_HANDLE )
		{
			Assert( 0 );
			return false;
		}
		m_IOContext.InitDiskFile( hFile );
	}

	m_pDecoder = bdec_decoder_new();
	if ( !m_pDecoder )
	{
		m_IOContext.Close();
		m_OwnedPreloadBuffer.Purge();
		return false;
	}

	bdec_file_io_t io;
	io.error = &BinkIOContext_t::BinkIO_Error;
	io.seek  = &BinkIOContext_t::BinkIO_Seek;
	io.read  = &BinkIOContext_t::BinkIO_Read;

	if ( !bdec_open_file( m_pDecoder, io, &m_IOContext ) )
	{
		Assert( 0 );
		bdec_decoder_free( m_pDecoder );
		m_pDecoder = NULL;

		m_IOContext.Close();
		m_OwnedPreloadBuffer.Purge();

		m_nBIKWidth = 64;
		m_nBIKHeight = 64;
		m_nFrameRate = 1;
		m_nFrameCount = 1;
		m_Material.Init( "debug/debugempty", TEXTURE_GROUP_OTHER );
		return false;
	}

	uint32_t nWidth = 0;
	uint32_t nHeight = 0;
	bool bTransparent = false;
	bdec_get_info( m_pDecoder, &nWidth, &nHeight, &bTransparent );

	m_nBIKWidth = (int)nWidth;
	m_nBIKHeight = (int)nHeight;
	m_bHasAlpha = bTransparent;

	float flFrameRate = bdec_get_frame_rate( m_pDecoder );
	float flFrameTime = bdec_get_frame_time( m_pDecoder );
	m_nFrameRate = ( flFrameRate > 0.0f ) ? (int)( flFrameRate + 0.5f ) : 30;
	m_flFrameTime = ( flFrameTime > 0.0f ) ? (double)flFrameTime : ( 1.0 / 30.0 );
	m_nFrameCount = (int)bdec_get_frame_count( m_pDecoder );
	m_nCurrentFrame = 0;
	m_nLastDecodedFrame = -1;
	m_bStarted = false;
	m_bPaused = false;
	m_flNextFrameTime = 0.0;

	m_YTextureRegenerator.SetParentMaterial( this, m_nBIKWidth, m_nBIKHeight );
#ifdef SUPPORT_BINK_ALPHA
	m_ATextureRegenerator.SetParentMaterial( this, m_nBIKWidth, m_nBIKHeight );
#endif
	m_CrTextureRegenerator.SetParentMaterial( this, m_nBIKWidth >> 1, m_nBIKHeight >> 1 );
	m_CbTextureRegenerator.SetParentMaterial( this, m_nBIKWidth >> 1, m_nBIKHeight >> 1 );

	CreateProceduralTextures( pMaterialName );
	CreateProceduralMaterial( pMaterialName );

	SetLooping( ( flags & BIK_LOOP ) != 0 );

	UpdateVolume();
	InitAudio();

	return true;
}

//-----------------------------------------------------------------------------
// Windows waveOut audio streaming (Win32 / Win64, downmixes multi-track 5.1 to stereo)
//-----------------------------------------------------------------------------
void CBIKMaterial::InitAudio()
{
#if defined( WIN32 ) && !defined( _X360 )
	if ( !m_pDecoder || ( m_nFlags & BIK_NO_AUDIO ) != 0 )
		return;

	uint32_t nTracks = bdec_get_audio_track_count( m_pDecoder );
	if ( nTracks == 0 )
		return;

	m_AudioTrackInfos.SetCount( nTracks );
	for ( uint32_t i = 0; i < nTracks; ++i )
	{
		m_AudioTrackInfos[i] = bdec_get_audio_track_info( m_pDecoder, i );
	}

	uint32_t nSampleRate = m_AudioTrackInfos[0].sampleRate;
	if ( nSampleRate == 0 )
		return;

	WAVEFORMATEX wfx;
	Q_memset( &wfx, 0, sizeof( wfx ) );
	wfx.wFormatTag      = WAVE_FORMAT_PCM;
	wfx.nChannels       = 2;
	wfx.nSamplesPerSec  = nSampleRate;
	wfx.wBitsPerSample  = 16;
	wfx.nBlockAlign     = ( wfx.nChannels * wfx.wBitsPerSample ) / 8;
	wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

	if ( waveOutOpen( &m_hWaveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL ) != MMSYSERR_NOERROR )
	{
		m_hWaveOut = NULL;
	}
#endif
}

void CBIKMaterial::ResetAudio()
{
#if defined( WIN32 ) && !defined( _X360 )
	if ( !m_hWaveOut )
		return;

	waveOutReset( m_hWaveOut );
	for ( int i = 0; i < NUM_AUDIO_BUFFERS; ++i )
	{
		if ( m_AudioSlots[i].m_Header.dwFlags & WHDR_PREPARED )
		{
			waveOutUnprepareHeader( m_hWaveOut, &m_AudioSlots[i].m_Header, sizeof( WAVEHDR ) );
		}
		Q_memset( &m_AudioSlots[i].m_Header, 0, sizeof( WAVEHDR ) );
	}
	m_nNextAudioSlot = 0;
#endif
}

void CBIKMaterial::DestroyAudio()
{
#if defined( WIN32 ) && !defined( _X360 )
	if ( !m_hWaveOut )
		return;

	ResetAudio();
	waveOutClose( m_hWaveOut );
	m_hWaveOut = NULL;
	m_AudioTrackInfos.Purge();
	m_AudioMixBuffer.Purge();
#endif
}

void CBIKMaterial::SubmitAudioFrame()
{
#if defined( WIN32 ) && !defined( _X360 )
	if ( !m_hWaveOut || !m_pDecoder )
		return;

	int nTracks = m_AudioTrackInfos.Count();
	if ( nTracks <= 0 )
		return;

	// Reclaim finished buffers
	for ( int i = 0; i < NUM_AUDIO_BUFFERS; ++i )
	{
		if ( ( m_AudioSlots[i].m_Header.dwFlags & WHDR_PREPARED ) && ( m_AudioSlots[i].m_Header.dwFlags & WHDR_DONE ) )
		{
			waveOutUnprepareHeader( m_hWaveOut, &m_AudioSlots[i].m_Header, sizeof( WAVEHDR ) );
			Q_memset( &m_AudioSlots[i].m_Header, 0, sizeof( WAVEHDR ) );
		}
	}

	// Determine the maximum number of sample frames produced across all tracks
	uint32_t nMaxFrames = 0;
	for ( int t = 0; t < nTracks; ++t )
	{
		bdec_audio_data_t data = bdec_get_audio_data( m_pDecoder, (uint32_t)t );
		uint32_t nValidBytes = ( data.dataSize < m_AudioTrackInfos[t].idealBufferSize ) ? data.dataSize : m_AudioTrackInfos[t].idealBufferSize;
		if ( !data.data || nValidBytes == 0 || data.channelCount == 0 )
			continue;

		uint32_t nBytesPerFrame = data.channelCount * sizeof( int16 );
		uint32_t nFrames = nValidBytes / nBytesPerFrame;
		if ( nFrames > nMaxFrames )
			nMaxFrames = nFrames;
	}

	if ( nMaxFrames == 0 )
		return;

	// Find a free audio buffer slot
	int nSlotIdx = -1;
	for ( int i = 0; i < NUM_AUDIO_BUFFERS; ++i )
	{
		int idx = ( m_nNextAudioSlot + i ) % NUM_AUDIO_BUFFERS;
		if ( !( m_AudioSlots[idx].m_Header.dwFlags & WHDR_PREPARED ) )
		{
			nSlotIdx = idx;
			m_nNextAudioSlot = ( idx + 1 ) % NUM_AUDIO_BUFFERS;
			break;
		}
	}

	if ( nSlotIdx < 0 )
		return;

	// Mix all Bink audio tracks (mono/stereo or 5.1 multi-track) down to interleaved stereo float
	m_AudioMixBuffer.SetCount( (int)( nMaxFrames * 2 ) );
	Q_memset( m_AudioMixBuffer.Base(), 0, nMaxFrames * 2 * sizeof( float ) );

	for ( int t = 0; t < nTracks; ++t )
	{
		bdec_audio_data_t data = bdec_get_audio_data( m_pDecoder, (uint32_t)t );
		uint32_t nValidBytes = ( data.dataSize < m_AudioTrackInfos[t].idealBufferSize ) ? data.dataSize : m_AudioTrackInfos[t].idealBufferSize;
		if ( !data.data || nValidBytes == 0 || data.channelCount == 0 )
			continue;

		const int16 *pSamples = reinterpret_cast< const int16 * >( data.data );
		uint32_t nBytesPerFrame = data.channelCount * sizeof( int16 );
		uint32_t nFrames = nValidBytes / nBytesPerFrame;
		if ( nFrames > nMaxFrames )
			nFrames = nMaxFrames;

		// Standard Portal 2 5.1 layout:
		//   Track 0: Front L/R (stereo)
		//   Track 1: Center (mono)
		//   Track 2: LFE (mono)
		//   Track 3+: Rear / Side L/R (stereo)
		float flGain = 1.0f;
		if ( nTracks > 1 )
		{
			if ( t == 1 )
				flGain = 0.7071f;
			else if ( t == 2 )
				flGain = 0.5f;
			else if ( t >= 3 )
				flGain = 0.7071f;
		}

		float *pMix = m_AudioMixBuffer.Base();
		if ( data.channelCount == 1 )
		{
			for ( uint32_t f = 0; f < nFrames; ++f )
			{
				float s = (float)pSamples[f] * flGain;
				pMix[ f * 2 + 0 ] += s;
				pMix[ f * 2 + 1 ] += s;
			}
		}
		else
		{
			for ( uint32_t f = 0; f < nFrames; ++f )
			{
				pMix[ f * 2 + 0 ] += (float)pSamples[ f * data.channelCount + 0 ] * flGain;
				pMix[ f * 2 + 1 ] += (float)pSamples[ f * data.channelCount + 1 ] * flGain;
			}
		}
	}

	// Normalize 5.1 downmix and apply current movie volume
	float flScale = m_flVolume * ( ( nTracks > 1 ) ? 0.7071f : 1.0f );

	AudioSlot_t &slot = m_AudioSlots[ nSlotIdx ];
	slot.m_PcmData.SetCount( (int)( nMaxFrames * 2 ) );
	int16 *pDst = slot.m_PcmData.Base();
	const float *pSrc = m_AudioMixBuffer.Base();
	uint32_t nTotalSamples = nMaxFrames * 2;
	for ( uint32_t s = 0; s < nTotalSamples; ++s )
	{
		float v = pSrc[s] * flScale;
		if ( v > 32767.0f )
			v = 32767.0f;
		else if ( v < -32768.0f )
			v = -32768.0f;
		pDst[s] = (int16)v;
	}

	Q_memset( &slot.m_Header, 0, sizeof( WAVEHDR ) );
	slot.m_Header.lpData = reinterpret_cast< LPSTR >( pDst );
	slot.m_Header.dwBufferLength = nTotalSamples * sizeof( int16 );

	if ( waveOutPrepareHeader( m_hWaveOut, &slot.m_Header, sizeof( WAVEHDR ) ) == MMSYSERR_NOERROR )
	{
		if ( waveOutWrite( m_hWaveOut, &slot.m_Header, sizeof( WAVEHDR ) ) != MMSYSERR_NOERROR )
		{
			waveOutUnprepareHeader( m_hWaveOut, &slot.m_Header, sizeof( WAVEHDR ) );
			Q_memset( &slot.m_Header, 0, sizeof( WAVEHDR ) );
		}
	}
#endif
}

void CBIKMaterial::UpdateVolume()
{
	if ( !m_pDecoder )
		return;

	if ( !( m_nFlags & BIK_NO_AUDIO ) )
	{
		static ConVarRef volumeConVar( "volume" );
		static ConVarRef movieVolumeScaleConVar( "movie_volume_scale" );
		float flVol = volumeConVar.GetFloat() * movieVolumeScaleConVar.GetFloat();
		if ( flVol < 0.0f )
			flVol = 0.0f;
		else if ( flVol > 1.0f )
			flVol = 1.0f;
		m_flVolume = flVol;
	}
}

bool CBIKMaterial::IsMovieResidentInMemory()
{
	if ( !m_pDecoder )
		return false;

	return m_bResidentInMemory;
}

static void ShutdownAndDeleteBinkMaterial( CBIKMaterial *pBIK )
{
	if ( !pBIK->Shutdown() )
	{
		DebuggerBreakIfDebugging();
	}
	delete pBIK;
}

bool CBIKMaterial::Shutdown( void )
{
	m_bShutdown = true;
	AUTO_LOCK( m_BinkUpdateMutex );
	if ( m_nQueuedUpdateCount != 0 )
	{
		CMatRenderContextPtr pRenderContext( materials );
		if ( pRenderContext->GetCallQueue() )
		{
			pRenderContext->GetCallQueue()->QueueCall( &ShutdownAndDeleteBinkMaterial, this );
			return false;
		}
	}
	Assert( m_nQueuedUpdateCount == 0 );

	DestroyAudio();
	DestroyProceduralMaterial();
	DestroyProceduralTextures();

	if ( m_pDecoder )
	{
		bdec_decoder_free( m_pDecoder );
		m_pDecoder = NULL;
	}
	Q_memset( m_Planes, 0, sizeof( m_Planes ) );

	m_IOContext.Close();
	m_OwnedPreloadBuffer.Purge();

	return true;
}

bool CBIKMaterial::IsVideoFinished()
{
	AUTO_LOCK( m_BinkFrameCountMutex );
	return m_bShutdown || ( ( m_nCurrentFrame >= m_nFrameCount ) && ( m_bLoops == false ) );
}

void CBIKMaterial::UpdateCurrentFrameIndex()
{
	AUTO_LOCK( m_BinkUpdateMutex );
	AUTO_LOCK( m_BinkFrameCountMutex );
	if ( m_pDecoder )
	{
		m_nCurrentFrame = (int)bdec_get_current_frame_num( m_pDecoder );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Updates our scene
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CBIKMaterial::Update( void )
{
	if ( IsVideoFinished() )
		return false;

	ThreadInterlockedIncrement( &m_nQueuedUpdateCount );

	CMatRenderContextPtr pRenderContext( materials );
	if ( pRenderContext->GetCallQueue() && bink_mat_queue_mode.GetBool() )
	{
		pRenderContext->GetCallQueue()->QueueCall( this, &CBIKMaterial::UpdateInternal );
	}
	else
	{
		UpdateInternal();

		if ( IsVideoFinished() )
			return false;
	}

	return true;
}

void CBIKMaterial::UpdateInternal()
{
	AUTO_LOCK( m_BinkUpdateMutex );

	ThreadInterlockedDecrement( &m_nQueuedUpdateCount );

	if ( !m_pDecoder || m_bShutdown || m_bPaused || m_nFrameCount <= 0 )
		return;

	if ( IsVideoFinished() )
		return;

	double flNow = Plat_FloatTime();
	if ( m_bStarted && flNow < m_flNextFrameTime )
		return;

	// If a long stall occurred (e.g. level load hitch), resync rather than fast-forwarding
	if ( m_bStarted && ( flNow - m_flNextFrameTime ) > 0.5 )
	{
		m_flNextFrameTime = flNow;
	}

	bool bDecodedAny = false;
	const int kMaxCatchupFrames = 4;
	for ( int nStep = 0; nStep < kMaxCatchupFrames; ++nStep )
	{
		uint32_t nCur = bdec_get_current_frame_num( m_pDecoder );
		if ( nCur >= (uint32_t)m_nFrameCount )
		{
			if ( m_bLoops )
			{
				bdec_goto_frame( m_pDecoder, 0 );
				nCur = 0;
			}
			else
			{
				UpdateCurrentFrameIndex();
				break;
			}
		}

		bdec_get_next_frame( m_pDecoder, m_Planes );
		m_nLastDecodedFrame = (int)nCur;
		SubmitAudioFrame();
		bDecodedAny = true;

		if ( !m_bStarted )
		{
			m_bStarted = true;
			m_flNextFrameTime = flNow + m_flFrameTime;
		}
		else
		{
			m_flNextFrameTime += m_flFrameTime;
		}

		UpdateCurrentFrameIndex();

		if ( IsVideoFinished() )
			break;

		if ( flNow < m_flNextFrameTime )
			break;
	}

	if ( bDecodedAny )
	{
		m_TextureY->Download();
#ifdef SUPPORT_BINK_ALPHA
		m_TextureA->Download();
#endif
		m_TextureCr->Download();
		m_TextureCb->Download();
	}
}

bool CBIKMaterial::ReadyForSwap( void )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	if ( !m_pDecoder || m_bPaused || m_bShutdown )
		return false;

	if ( !m_bStarted )
		return true;

	return ( Plat_FloatTime() >= m_flNextFrameTime );
}

IMaterial *CBIKMaterial::GetMaterial()
{
	return m_Material;
}

void CBIKMaterial::GetTexCoordRange( float *pMaxU, float *pMaxV )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	if ( m_TextureY == NULL )
	{
		*pMaxU = *pMaxV = 1.0f;
		return;
	}

	int nTextureWidth = m_TextureY->GetActualWidth();
	int nTextureHeight = m_TextureY->GetActualHeight();
	if ( nTextureWidth )
		*pMaxU = (float)m_nBIKWidth / (float)nTextureWidth;
	else
		*pMaxU = 0.0f;

	if ( nTextureHeight )
		*pMaxV = (float)m_nBIKHeight / (float)nTextureHeight;
	else
		*pMaxV = 0.0f;
}

void CBIKMaterial::GetFrameSize( int *pWidth, int *pHeight )
{
	*pWidth = m_nBIKWidth;
	*pHeight = m_nBIKHeight;
}

void CBIKMaterial::CreateProceduralTextures( const char *pTextureName )
{
	int nWidth, nHeight;

	char textureName[MAX_PATH];
	Q_strncpy( textureName, pTextureName, MAX_PATH - 1 );
	Q_StripExtension( textureName, textureName, sizeof( textureName ) );
	Q_strncat( textureName, "Y", MAX_PATH );

	unsigned int nTextureFlags = ( TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_PROCEDURAL | TEXTUREFLAGS_SINGLECOPY | TEXTUREFLAGS_NOLOD );

	nWidth = m_nBIKWidth;
	nHeight = m_nBIKHeight;
	m_TextureY.InitProceduralTexture( textureName, "bik", nWidth, nHeight, BINK_SHADER_IMAGE_FORMAT, nTextureFlags );
	m_TextureY->SetTextureRegenerator( &m_YTextureRegenerator );

#ifdef SUPPORT_BINK_ALPHA
	Q_strncpy( textureName, pTextureName, MAX_PATH - 1 );
	Q_StripExtension( textureName, textureName, sizeof( textureName ) );
	Q_strncat( textureName, "A", MAX_PATH );

	m_TextureA.InitProceduralTexture( textureName, "bik", nWidth, nHeight, BINK_SHADER_IMAGE_FORMAT, nTextureFlags );
	m_TextureA->SetTextureRegenerator( &m_ATextureRegenerator );
#endif

	Q_strncpy( textureName, pTextureName, MAX_PATH - 1 );
	Q_StripExtension( textureName, textureName, sizeof( textureName ) );
	Q_strncat( textureName, "Cr", MAX_PATH );

	nWidth = m_nBIKWidth >> 1;
	nHeight = m_nBIKHeight >> 1;
	m_TextureCr.InitProceduralTexture( textureName, "bik", nWidth, nHeight, BINK_SHADER_IMAGE_FORMAT, nTextureFlags );
	m_TextureCr->SetTextureRegenerator( &m_CrTextureRegenerator );

	Q_strncpy( textureName, pTextureName, MAX_PATH - 1 );
	Q_StripExtension( textureName, textureName, sizeof( textureName ) );
	Q_strncat( textureName, "Cb", MAX_PATH );

	m_TextureCb.InitProceduralTexture( textureName, "bik", nWidth, nHeight, BINK_SHADER_IMAGE_FORMAT, nTextureFlags );
	m_TextureCb->SetTextureRegenerator( &m_CbTextureRegenerator );

#ifdef _GAMECONSOLE
	Assert( !m_pScratchTexture );
	m_pScratchTexture = CreateVTFTexture();
#endif
}

void CBIKMaterial::DestroyProceduralTexture( CTextureReference &texture )
{
	if ( texture )
	{
		texture->SetTextureRegenerator( NULL );
		texture.Shutdown( true );
	}
}

void CBIKMaterial::DestroyProceduralTextures()
{
#ifdef _GAMECONSOLE
	DestroyVTFTexture( m_pScratchTexture );
	m_pScratchTexture = NULL;
#endif

	DestroyProceduralTexture( m_TextureY );
#ifdef SUPPORT_BINK_ALPHA
	DestroyProceduralTexture( m_TextureA );
#endif
	DestroyProceduralTexture( m_TextureCr );
	DestroyProceduralTexture( m_TextureCb );
}

void CBIKMaterial::CreateProceduralMaterial( const char *pMaterialName )
{
	char vmtfilename[ 512 ];
	V_strcpy_safe( vmtfilename, pMaterialName );
	Q_SetExtension( vmtfilename, ".vmt", sizeof( vmtfilename ) );

	KeyValues *pVMTKeyValues = new KeyValues( "Bik" );
	if ( bink_try_load_vmt.GetBool() && pVMTKeyValues->LoadFromFile( g_pFullFileSystem, vmtfilename, "GAME" ) )
	{
		// use VMT settings
	}
	else
	{
		pVMTKeyValues->SetString( "$ytexture", m_TextureY->GetName() );
#ifdef SUPPORT_BINK_ALPHA
		pVMTKeyValues->SetString( "$atexture", m_TextureA->GetName() );
#endif
		pVMTKeyValues->SetString( "$crtexture", m_TextureCr->GetName() );
		pVMTKeyValues->SetString( "$cbtexture", m_TextureCb->GetName() );
		pVMTKeyValues->SetInt( "$nofog", 1 );
		pVMTKeyValues->SetInt( "$spriteorientation", 3 );
		pVMTKeyValues->SetInt( "$translucent", 1 );
		pVMTKeyValues->SetInt( "$vertexcolor", 1 );
		pVMTKeyValues->SetInt( "$vertexalpha", 1 );
		pVMTKeyValues->SetInt( "$nolod", 1 );
		pVMTKeyValues->SetInt( "$nomip", 1 );
		pVMTKeyValues->SetInt( "$nobasetexture", 1 );
	}

	m_Material.Init( pMaterialName, pVMTKeyValues );
	m_Material->Refresh();
}

void CBIKMaterial::DestroyProceduralMaterial()
{
	m_Material.Shutdown( true );
}

int CBIKMaterial::GetFrameRate()
{
	return m_nFrameRate;
}

int CBIKMaterial::GetFrameCount()
{
	return m_nFrameCount;
}

void CBIKMaterial::SetFrame( float flFrame )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	int nFrame = (int)flFrame;
	if ( nFrame < 0 )
		nFrame = 0;
	if ( m_nFrameCount > 0 && nFrame >= m_nFrameCount )
		nFrame = m_nFrameCount - 1;

	CMatRenderContextPtr pRenderContext( materials );
	if ( pRenderContext->GetCallQueue() && bink_mat_queue_mode.GetBool() )
	{
		pRenderContext->GetCallQueue()->QueueCall( this, &CBIKMaterial::SetFrameInternal, nFrame );
	}
	else
	{
		SetFrameInternal( nFrame );
	}
}

void CBIKMaterial::SetFrameInternal( int nFrame )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	if ( !m_pDecoder || m_bShutdown || m_nFrameCount <= 0 )
		return;

	if ( nFrame < 0 )
		nFrame = 0;
	if ( nFrame >= m_nFrameCount )
		nFrame = m_nFrameCount - 1;

	if ( m_nLastDecodedFrame == nFrame && m_bStarted )
	{
		UpdateCurrentFrameIndex();
		return;
	}

	ResetAudio();

	// libbinkdec's bdec_goto_frame only moves currentFrame without decoding prior
	// keyframes/delta frames. Always decode forward from keyframe 0 when seeking
	// backwards or before frame 0 has been decoded so delta/skip blocks stay valid.
	int nStartFrame;
	if ( m_nLastDecodedFrame < 0 || nFrame < m_nLastDecodedFrame )
	{
		bdec_goto_frame( m_pDecoder, 0 );
		nStartFrame = 0;
	}
	else
	{
		nStartFrame = m_nLastDecodedFrame + 1;
	}

	for ( int f = nStartFrame; f <= nFrame; ++f )
	{
		bdec_get_next_frame( m_pDecoder, m_Planes );
		m_nLastDecodedFrame = f;
	}

	m_TextureY->Download();
#ifdef SUPPORT_BINK_ALPHA
	m_TextureA->Download();
#endif
	m_TextureCr->Download();
	m_TextureCb->Download();

	m_bStarted = true;
	m_flNextFrameTime = Plat_FloatTime() + m_flFrameTime;
	UpdateCurrentFrameIndex();
}

int CBIKMaterial::GetFrame( void )
{
	AUTO_LOCK( m_BinkFrameCountMutex );
	return m_nCurrentFrame;
}

void CBIKMaterial::Pause( void )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	if ( !m_bPaused )
	{
		m_bPaused = true;
		m_flPauseStartTime = Plat_FloatTime();
#if defined( WIN32 ) && !defined( _X360 )
		if ( m_hWaveOut )
		{
			waveOutPause( m_hWaveOut );
		}
#endif
	}
}

void CBIKMaterial::Unpause( void )
{
	AUTO_LOCK( m_BinkUpdateMutex );

	if ( m_bPaused )
	{
		double flPausedDuration = Plat_FloatTime() - m_flPauseStartTime;
		if ( m_bStarted )
		{
			m_flNextFrameTime += flPausedDuration;
		}
		m_bPaused = false;
#if defined( WIN32 ) && !defined( _X360 )
		if ( m_hWaveOut )
		{
			waveOutRestart( m_hWaveOut );
		}
#endif
	}
}

//-----------------------------------------------------------------------------
// Implementation of IBik
//-----------------------------------------------------------------------------
class CBik : public CBaseAppSystem< IBik >
{
public:
	CBik();

	// Inherited from IAppSystem
	virtual bool Connect( CreateInterfaceFn factory );
	virtual void Disconnect();
	virtual void *QueryInterface( const char *pInterfaceName );
	virtual InitReturnVal_t Init();
	virtual void Shutdown();

	// Inherited from IBik
	virtual BIKMaterial_t CreateMaterial( const char *pMaterialName, const char *pFileName, const char *pPathID, int flags );
	virtual void DestroyMaterial( BIKMaterial_t hMaterial );
	virtual bool Update( BIKMaterial_t hMaterial );
	virtual bool ReadyForSwap( BIKMaterial_t hMaterial );
	virtual IMaterial *GetMaterial( BIKMaterial_t hMaterial );
	virtual void GetTexCoordRange( BIKMaterial_t hMaterial, float *pMaxU, float *pMaxV );
	virtual void GetFrameSize( BIKMaterial_t hMaterial, int *pWidth, int *pHeight );
	virtual int GetFrameRate( BIKMaterial_t hMaterial );
	virtual int GetFrame( BIKMaterial_t hMaterial );
	virtual void SetFrame( BIKMaterial_t hMaterial, float flFrame );
	virtual int GetFrameCount( BIKMaterial_t hMaterial );
#ifdef WIN32
#if !defined( _X360 )
	virtual bool SetDirectSoundDevice( void *pDevice );
	virtual bool SetMilesSoundDevice( void *pDevice );
#else
	virtual bool HookXAudio( void );
#endif
#elif defined( LINUX )
	virtual bool SetSDLDevice( int frequency, uint16 format, int nchannels );
	virtual bool SDLMixerAudioCallback( void *stream, int len );
#endif

#if defined( _PS3 )
	virtual bool SetPS3SoundDevice( int nChannelCount );
#endif

	virtual void Pause( BIKMaterial_t hMaterial );
	virtual void Unpause( BIKMaterial_t hMaterial );

	virtual int GetGlobalMaterialAllocationNumber( void ) { return s_nMaterialAllocation; }

	virtual bool PrecacheMovie( const char *pFileName, const char *pPathID );
	virtual void *GetPrecachedMovie( const char *pFileName );
	virtual void EvictPrecachedMovie( const char *pFileName );
	virtual void EvictAllPrecachedMovies();

	const CUtlBuffer *GetPrecachedMovieBuffer( const char *pFileName );
	void DumpPrecachedMovieList();

	virtual void UpdateVolume( BIKMaterial_t hMaterial );
	virtual bool IsMovieResidentInMemory( BIKMaterial_t hMaterial );

private:
	static void *BinkMemAlloc( size_t bytes ) { return malloc( bytes ); }
	static void BinkMemFree( void *ptr ) { free( ptr ); }
	static void BinkLogFunc( const char *msg ) { Warning( "[libbinkdec] %s\n", msg ); }

	CUtlLinkedList< CBIKMaterial *, BIKMaterial_t > m_BIKMaterials;
	static int s_nMaterialAllocation;

	CUtlVector< PrecachedMovie_t > m_PrecachedMovies;
};

int CBik::s_nMaterialAllocation = 0;

static CBik g_BIK;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CBik, IBik, BIK_INTERFACE_VERSION, g_BIK );

static const CUtlBuffer *Bik_GetPrecachedMovieBuffer( const char *pFileName )
{
	return g_BIK.GetPrecachedMovieBuffer( pFileName );
}

CBik::CBik()
{
}

bool CBik::Connect( CreateInterfaceFn factory )
{
	if ( IsGameConsole() )
	{
		return true;
	}

	ConnectTier1Libraries( &factory, 1 );
	ConnectTier2Libraries( &factory, 1 );
	if ( !( g_pFullFileSystem && materials ) )
	{
		Msg( "Bik failed to connect to a required system\n" );
	}
	return ( g_pFullFileSystem && materials );
}

void CBik::Disconnect( void )
{
}

void *CBik::QueryInterface( const char *pInterfaceName )
{
	if ( !Q_strncmp( pInterfaceName, BIK_INTERFACE_VERSION, Q_strlen( BIK_INTERFACE_VERSION ) + 1 ) )
		return (IBik *)this;

	return NULL;
}

InitReturnVal_t CBik::Init()
{
	bdec_set_memory_funcs( BinkMemAlloc, BinkMemFree );
	bdec_set_log_func( BinkLogFunc );
	return INIT_OK;
}

void CBik::Shutdown()
{
}

BIKMaterial_t CBik::CreateMaterial( const char *pMaterialName, const char *pFileName, const char *pPathID, int flags )
{
	char fixedMaterialName[MAX_PATH];
	V_strncpy( fixedMaterialName, pMaterialName, sizeof( fixedMaterialName ) );
	V_FixSlashes( fixedMaterialName, '/' );

	BIKMaterial_t h = m_BIKMaterials.AddToTail();
	m_BIKMaterials[h] = new CBIKMaterial;
	if ( m_BIKMaterials[h]->Init( fixedMaterialName, pFileName, pPathID, flags ) == false )
	{
		delete m_BIKMaterials[h];
		m_BIKMaterials.Remove( h );
		return BIKMATERIAL_INVALID;
	}

	s_nMaterialAllocation++;

	return h;
}

void CBik::DestroyMaterial( BIKMaterial_t h )
{
	if ( h != BIKMATERIAL_INVALID )
	{
		if ( m_BIKMaterials[h]->Shutdown() )
		{
			delete m_BIKMaterials[h];
		}
		m_BIKMaterials.Remove( h );
	}
}

bool CBik::Update( BIKMaterial_t hMaterial )
{
	if ( hMaterial == BIKMATERIAL_INVALID )
		return false;

	return m_BIKMaterials[hMaterial]->Update();
}

bool CBik::ReadyForSwap( BIKMaterial_t hMaterial )
{
	Assert( hMaterial != BIKMATERIAL_INVALID );
	if ( hMaterial == BIKMATERIAL_INVALID )
	{
		return true;
	}

	return m_BIKMaterials[hMaterial]->ReadyForSwap();
}

IMaterial *CBik::GetMaterial( BIKMaterial_t h )
{
	if ( h != BIKMATERIAL_INVALID )
		return m_BIKMaterials[h]->GetMaterial();

	return NULL;
}

void CBik::GetTexCoordRange( BIKMaterial_t h, float *pMaxU, float *pMaxV )
{
	if ( h != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[h]->GetTexCoordRange( pMaxU, pMaxV );
	}
	else
	{
		*pMaxU = *pMaxV = 1.0f;
	}
}

void CBik::GetFrameSize( BIKMaterial_t h, int *pWidth, int *pHeight )
{
	if ( h != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[h]->GetFrameSize( pWidth, pHeight );
	}
	else
	{
		*pWidth = *pHeight = 1;
	}
}

int CBik::GetFrameRate( BIKMaterial_t h )
{
	if ( h == BIKMATERIAL_INVALID )
		return -1;

	return m_BIKMaterials[h]->GetFrameRate();
}

int CBik::GetFrameCount( BIKMaterial_t h )
{
	if ( h == BIKMATERIAL_INVALID )
		return -1;

	return m_BIKMaterials[h]->GetFrameCount();
}

void CBik::SetFrame( BIKMaterial_t h, float flFrame )
{
	if ( h != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[h]->SetFrame( flFrame );
	}
}

#if defined( WIN32 )
#if !defined( _X360 )
bool CBik::SetDirectSoundDevice( void *pDevice )
{
	// libbinkdec audio uses waveOut directly; return true so engine audio init succeeds.
	return true;
}

bool CBik::SetMilesSoundDevice( void *pDevice )
{
	// libbinkdec audio uses waveOut directly; return true so engine audio init succeeds.
	return true;
}
#else
bool CBik::HookXAudio( void )
{
	return true;
}
#endif
#elif defined( LINUX )
bool CBik::SetSDLDevice( int frequency, uint16 format, int nchannels )
{
	return true;
}

bool CBik::SDLMixerAudioCallback( void *stream, int len )
{
	return false;
}
#endif

#if defined( _PS3 )
bool CBik::SetPS3SoundDevice( int nChannelCount )
{
	return true;
}
#endif

int CBik::GetFrame( BIKMaterial_t hMaterial )
{
	if ( hMaterial != BIKMATERIAL_INVALID )
	{
		return m_BIKMaterials[hMaterial]->GetFrame();
	}

	return -1;
}

void CBik::Pause( BIKMaterial_t hMaterial )
{
	if ( hMaterial != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[hMaterial]->Pause();
	}
}

void CBik::Unpause( BIKMaterial_t hMaterial )
{
	if ( hMaterial != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[hMaterial]->Unpause();
	}
}

bool CBik::PrecacheMovie( const char *pFileName, const char *pPathID )
{
	if ( GetPrecachedMovie( pFileName ) )
	{
		return true;
	}

	MEM_ALLOC_CREDIT();

	char pBIKFileName[ 512 ];
	char pFullBIKFileName[ 512 ];
	Q_snprintf( pBIKFileName, sizeof( pBIKFileName ), "%s", pFileName );
	Q_DefaultExtension( pBIKFileName, ".bik", sizeof( pBIKFileName ) );

	PathTypeQuery_t pathType;
	if ( !g_pFullFileSystem->RelativePathToFullPath( pBIKFileName, pPathID, pFullBIKFileName, sizeof( pFullBIKFileName ), GetMoviePathFilter(), &pathType ) )
	{
		return false;
	}

	const char *pBaseName = V_UnqualifiedFileName( pFullBIKFileName );
	int iIndex = m_PrecachedMovies.AddToTail();
	m_PrecachedMovies[iIndex].m_BaseName = pBaseName;

	if ( !g_pFullFileSystem->ReadFile( pFullBIKFileName, NULL, m_PrecachedMovies[iIndex].m_MemoryBuffer ) )
	{
		m_PrecachedMovies.Remove( iIndex );
		return false;
	}

	return true;
}

const CUtlBuffer *CBik::GetPrecachedMovieBuffer( const char *pFileName )
{
	const char *pBaseName = V_UnqualifiedFileName( pFileName );
	for ( int i = 0; i < m_PrecachedMovies.Count(); i++ )
	{
		if ( !V_stricmp( m_PrecachedMovies[i].m_BaseName.Get(), pBaseName ) )
		{
			return &m_PrecachedMovies[i].m_MemoryBuffer;
		}
	}

	return NULL;
}

void *CBik::GetPrecachedMovie( const char *pFileName )
{
	const CUtlBuffer *pBuf = GetPrecachedMovieBuffer( pFileName );
	return pBuf ? const_cast< void * >( pBuf->Base() ) : NULL;
}

void CBik::EvictPrecachedMovie( const char *pFileName )
{
	const char *pBaseName = V_UnqualifiedFileName( pFileName );
	for ( int i = 0; i < m_PrecachedMovies.Count(); i++ )
	{
		if ( !V_stricmp( m_PrecachedMovies[i].m_BaseName.Get(), pBaseName ) )
		{
			m_PrecachedMovies.Remove( i );
			break;
		}
	}
}

void CBik::EvictAllPrecachedMovies()
{
	m_PrecachedMovies.Purge();
}

void CBik::UpdateVolume( BIKMaterial_t hMaterial )
{
	if ( hMaterial != BIKMATERIAL_INVALID )
	{
		m_BIKMaterials[hMaterial]->UpdateVolume();
	}
}

bool CBik::IsMovieResidentInMemory( BIKMaterial_t hMaterial )
{
	if ( hMaterial != BIKMATERIAL_INVALID )
	{
		return m_BIKMaterials[hMaterial]->IsMovieResidentInMemory();
	}

	return false;
}

void CBik::DumpPrecachedMovieList()
{
	Msg( "-- %d precached bink movies -- \n", m_PrecachedMovies.Count() );
	for ( int i = 0; i < m_PrecachedMovies.Count(); ++i )
	{
		Msg( "%d: %s, %d bytes\n", i, m_PrecachedMovies[i].m_BaseName.String(), m_PrecachedMovies[i].m_MemoryBuffer.Size() );
	}
}

CON_COMMAND( bink_dump_precached_movies, "Dumps information about all precached Bink movies" )
{
	g_BIK.DumpPrecachedMovieList();
}

#endif
