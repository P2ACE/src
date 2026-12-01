//========= Copyright (c) 1996-2005, Valve Corporation, All rights reserved. ============//
//
// Purpose: 
//
// $NoKeywords: $
//=============================================================================//


#include "audio_pch.h"
#include "snd_mp3_source.h"
#include "vaudio/ivaudio.h"

#if defined( _MSC_VER )
#pragma warning( push )
#pragma warning( disable : 4244 4267 4334 4456 4457 )
#endif
#define MINIMP3_IMPLEMENTATION
#include "../../../thirdparty/minimp3/minimp3.h"
#if defined( _MSC_VER )
#pragma warning( pop )
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

//-----------------------------------------------------------------------------
// Purpose: Cross-platform MP3 stream decoder using minimp3 (replaces Miles)
//-----------------------------------------------------------------------------
class CMinimp3Stream : public IAudioStream
{
public:
	CMinimp3Stream()
		: m_pHandler( NULL )
		, m_sampleRate( 0 )
		, m_channels( 0 )
		, m_inPos( 0 )
		, m_inLen( 0 )
		, m_outPos( 0 )
		, m_outLen( 0 )
		, m_streamPos( 0 )
		, m_bEOF( false )
		, m_bNeedSeek( true )
	{
		mp3dec_init( &m_dec );
	}

	bool Init( IAudioStreamEvent *pHandler )
	{
		m_pHandler = pHandler;
		if ( !m_pHandler )
			return false;

		mp3dec_init( &m_dec );
		m_inPos = 0;
		m_inLen = 0;
		m_outPos = 0;
		m_outLen = 0;
		m_streamPos = 0;
		m_bEOF = false;
		m_bNeedSeek = true;

		// Probe first valid MP3 frame header without consuming it
		for ( int attempts = 0; attempts < 16; ++attempts )
		{
			RefillInput();
			int avail = m_inLen - m_inPos;
			if ( avail <= 0 )
				return false;

			mp3dec_frame_info_t info;
			memset( &info, 0, sizeof( info ) );
			int samples = mp3dec_decode_frame( &m_dec, m_inBuf + m_inPos, avail, NULL, &info );
			if ( samples > 0 && info.hz > 0 && info.channels > 0 )
			{
				m_sampleRate = info.hz;
				m_channels = info.channels;
				if ( info.frame_offset > 0 )
				{
					m_inPos += info.frame_offset;
					m_streamPos += info.frame_offset;
				}
				mp3dec_init( &m_dec );
				return true;
			}
			if ( info.frame_bytes > 0 )
			{
				m_inPos += info.frame_bytes;
				m_streamPos += info.frame_bytes;
			}
			else
			{
				if ( m_bEOF )
					return false;
				// Advance past undecodable chunk if buffer is full
				if ( avail >= (int)sizeof( m_inBuf ) )
				{
					m_inPos += avail / 2;
					m_streamPos += avail / 2;
				}
			}
		}
		return false;
	}

	virtual ~CMinimp3Stream() {}

	virtual int Decode( void *pBuffer, unsigned int bufferSize )
	{
		if ( !pBuffer || bufferSize == 0 )
			return 0;

		uint8 *pDst = (uint8 *)pBuffer;
		unsigned int totalOut = 0;

		while ( totalOut < bufferSize )
		{
			// Drain buffered PCM samples first
			if ( m_outPos < m_outLen )
			{
				unsigned int availOut = (unsigned int)( m_outLen - m_outPos );
				unsigned int toCopy = bufferSize - totalOut;
				if ( availOut < toCopy )
					toCopy = availOut;
				memcpy( pDst + totalOut, (const uint8 *)m_outBuf + m_outPos, toCopy );
				m_outPos += (int)toCopy;
				totalOut += toCopy;
				if ( totalOut >= bufferSize )
					break;
			}

			// Need another decoded frame
			RefillInput();
			int availIn = m_inLen - m_inPos;
			if ( availIn <= 0 )
				break;

			mp3dec_frame_info_t info;
			memset( &info, 0, sizeof( info ) );
			int samples = mp3dec_decode_frame( &m_dec, m_inBuf + m_inPos, availIn, m_outBuf, &info );
			if ( info.frame_bytes > 0 )
			{
				m_inPos += info.frame_bytes;
				m_streamPos += info.frame_bytes;
			}

			if ( samples > 0 && info.channels > 0 )
			{
				m_outPos = 0;
				m_outLen = samples * info.channels * (int)sizeof( mp3d_sample_t );
			}
			else if ( info.frame_bytes == 0 )
			{
				if ( m_bEOF )
					break;
				// Prevent infinite loop on malformed data
				break;
			}
		}

		return (int)totalOut;
	}

	virtual int GetOutputBits() { return 16; }
	virtual int GetOutputRate() { return m_sampleRate; }
	virtual int GetOutputChannels() { return m_channels; }
	virtual unsigned int GetPosition() { return m_streamPos; }

	virtual void SetPosition( unsigned int position )
	{
		mp3dec_init( &m_dec );
		m_inPos = 0;
		m_inLen = 0;
		m_outPos = 0;
		m_outLen = 0;
		m_streamPos = position;
		m_bEOF = false;
		m_bNeedSeek = true;
	}

private:
	void RefillInput()
	{
		if ( m_bEOF )
			return;

		int avail = m_inLen - m_inPos;
		if ( avail >= 16384 )
			return;

		if ( m_inPos > 0 && avail > 0 )
		{
			memmove( m_inBuf, m_inBuf + m_inPos, avail );
		}
		m_inLen = avail;
		m_inPos = 0;

		int want = (int)sizeof( m_inBuf ) - m_inLen;
		if ( want <= 0 )
			return;

		int reqOffset = m_bNeedSeek ? (int)m_streamPos : -1;
		m_bNeedSeek = false;
		int got = m_pHandler->StreamRequestData( m_inBuf + m_inLen, want, reqOffset );
		if ( got > 0 )
		{
			m_inLen += got;
		}
		if ( got < want )
		{
			m_bEOF = true;
		}
	}

	IAudioStreamEvent	*m_pHandler;
	mp3dec_t			m_dec;
	int					m_sampleRate;
	int					m_channels;
	uint8_t				m_inBuf[32768];
	int					m_inPos;
	int					m_inLen;
	mp3d_sample_t		m_outBuf[MINIMP3_MAX_SAMPLES_PER_FRAME];
	int					m_outPos;
	int					m_outLen;
	unsigned int		m_streamPos;
	bool				m_bEOF;
	bool				m_bNeedSeek;
};

class CMinimp3VAudio : public IVAudio
{
public:
	virtual ~CMinimp3VAudio() {}

	virtual IAudioStream *CreateMP3StreamDecoder( IAudioStreamEvent *pEventHandler )
	{
		CMinimp3Stream *pStream = new CMinimp3Stream;
		if ( !pStream->Init( pEventHandler ) )
		{
			delete pStream;
			return NULL;
		}
		return pStream;
	}

	virtual void DestroyMP3StreamDecoder( IAudioStream *pDecoder )
	{
		delete pDecoder;
	}

	virtual void *CreateMilesAudioEngine()
	{
		return NULL;
	}

	virtual void DestroyMilesAudioEngine( void *pEngine )
	{
	}
};

IVAudio *CreateMinimp3VAudio()
{
	return new CMinimp3VAudio;
}

extern IVAudio *vaudio;

static const int MP3_BUFFER_SIZE = 16384;

//-----------------------------------------------------------------------------
// Purpose: Mixer for ADPCM encoded audio
//-----------------------------------------------------------------------------
class CAudioMixerWaveMP3 : public CAudioMixerWave, public IAudioStreamEvent
{
public:
	CAudioMixerWaveMP3( IWaveData *data );
	~CAudioMixerWaveMP3( void );
	
	virtual void Mix( IAudioDevice *pDevice, channel_t *pChannel, void *pData, int outputOffset, int inputOffset, fixedint fracRate, int outCount, int timecompress );
	virtual int	 GetOutputData( void **pData, int sampleCount, char copyBuf[AUDIOSOURCE_COPYBUF_SIZE] );

	// need to override this to fixup blocks
	// UNDONE: This doesn't quite work with MP3 - we need a MP3 position, not a sample position
	void SetSampleStart( int newPosition );

	int GetPositionForSave() { return m_pStream->GetPosition(); }
	void SetPositionFromSaved(int position) { m_pStream->SetPosition(position); }

	// IAudioStreamEvent
	virtual int StreamRequestData( void *pBuffer, int bytesRequested, int offset );

	virtual void SetStartupDelaySamples( int delaySamples );
	virtual int GetMixSampleSize() { return CalcSampleSize( 16, m_channelCount ); }

	bool IsValid() { return m_pStream != NULL; }

	virtual int GetStreamOutputRate() { return m_pStream->GetOutputRate(); }

private:
	bool					DecodeBlock( void );
	void					GetID3HeaderOffset();


	IAudioStream			*m_pStream;
	char					m_samples[MP3_BUFFER_SIZE];
	int						m_sampleCount;
	int						m_samplePosition;
	int						m_channelCount;
	int						m_offset;
	int						m_delaySamples;
	int						m_headerOffset;
};


CAudioMixerWaveMP3::CAudioMixerWaveMP3( IWaveData *data ) : CAudioMixerWave( data ) 
{
	m_sampleCount = 0;
	m_samplePosition = 0;
	m_offset = 0;
	m_delaySamples = 0;
	m_headerOffset = 0;
	m_pStream = NULL;
	if ( vaudio )
		m_pStream = vaudio->CreateMP3StreamDecoder( static_cast<IAudioStreamEvent *>(this) );
	if ( m_pStream )
	{
		m_channelCount = m_pStream->GetOutputChannels();
		//Assert( m_pStream->GetOutputRate() == m_pData->Source().SampleRate() );
	}
}


CAudioMixerWaveMP3::~CAudioMixerWaveMP3( void )
{
	if ( m_pStream )
	{
		vaudio->DestroyMP3StreamDecoder( m_pStream );
		m_pStream = NULL;
	}
}


void CAudioMixerWaveMP3::Mix( IAudioDevice *pDevice, channel_t *pChannel, void *pData, int outputOffset, int inputOffset, fixedint fracRate, int outCount, int timecompress )
{
	if ( m_channelCount == 1 )
		pDevice->Mix16Mono( pChannel, (short *)pData, outputOffset, inputOffset, fracRate, outCount, timecompress );
	else
		pDevice->Mix16Stereo( pChannel, (short *)pData, outputOffset, inputOffset, fracRate, outCount, timecompress );
}


// Some MP3 files are wrapped in ID3
void CAudioMixerWaveMP3::GetID3HeaderOffset()
{
	char copyBuf[AUDIOSOURCE_COPYBUF_SIZE];
	byte *pData;

	int bytesRead = m_pData->ReadSourceData( (void **)&pData, 0, 10, copyBuf );
	if ( bytesRead < 10 )
		return;

	m_headerOffset = 0;
	if (( pData[ 0 ] == 0x49 ) &&
		( pData[ 1 ] == 0x44 ) &&
		( pData[ 2 ] == 0x33 ) &&
		( pData[ 3 ] < 0xff ) &&
		( pData[ 4 ] < 0xff ) &&
		( pData[ 6 ] < 0x80 ) &&
		( pData[ 7 ] < 0x80 ) &&
		( pData[ 8 ] < 0x80 ) &&
		( pData[ 9 ] < 0x80 ) )
	{
		// this is in id3 file
		// compute the size of the wrapper and skip it
		m_headerOffset = 10 + ( pData[9] | (pData[8]<<7) | (pData[7]<<14) | (pData[6]<<21) );
   }
}

int CAudioMixerWaveMP3::StreamRequestData( void *pBuffer, int bytesRequested, int offset )
{
	if ( offset < 0 )
	{
		offset = m_offset;
	}
	else
	{
		m_offset = offset;
	}
	// read the data out of the source
	int totalBytesRead = 0;

	if ( offset == 0 )
	{
		// top of file, check for ID3 wrapper
		GetID3HeaderOffset();
	}

	offset += m_headerOffset; // skip any id3 header/wrapper
	
	while ( bytesRequested > 0 )
	{
		char *pOutputBuffer = (char *)pBuffer;
		pOutputBuffer += totalBytesRead;

		void *pData = NULL;
		int bytesRead = m_pData->ReadSourceData( &pData, offset + totalBytesRead, bytesRequested, pOutputBuffer );
		
		if ( !bytesRead )
			break;
		if ( bytesRead > bytesRequested )
		{
			bytesRead = bytesRequested;
		}
		// if the source is buffering it, copy it to the MP3 decomp buffer
		if ( pData != pOutputBuffer )
		{
			memcpy( pOutputBuffer, pData, bytesRead );
		}
		totalBytesRead += bytesRead;
		bytesRequested -= bytesRead;
	}

	m_offset += totalBytesRead;
	return totalBytesRead;
}

bool CAudioMixerWaveMP3::DecodeBlock()
{
	m_sampleCount = m_pStream->Decode( m_samples, sizeof(m_samples) );
	m_samplePosition = 0;
	return m_sampleCount > 0;
}

//-----------------------------------------------------------------------------
// Purpose: Read existing buffer or decompress a new block when necessary
// Input  : **pData - output data pointer
//			sampleCount - number of samples (or pairs)
// Output : int - available samples (zero to stop decoding)
//-----------------------------------------------------------------------------
int CAudioMixerWaveMP3::GetOutputData( void **pData, int sampleCount, char copyBuf[AUDIOSOURCE_COPYBUF_SIZE] )
{
	if ( m_samplePosition >= m_sampleCount )
	{
		if ( !DecodeBlock() )
			return 0;
	}

	if ( m_samplePosition < m_sampleCount )
	{
		int sampleSize = m_channelCount * 2;
		*pData = (void *)(m_samples + m_samplePosition);
		int available = m_sampleCount - m_samplePosition;
		int bytesRequired = sampleCount * sampleSize;
		if ( available > bytesRequired )
			available = bytesRequired;

		m_samplePosition += available;
		
		int samples_loaded = available / sampleSize;

		// update count of max samples loaded in CAudioMixerWave

		CAudioMixerWave::m_sample_max_loaded += samples_loaded;

		// update index of last sample loaded

		CAudioMixerWave::m_sample_loaded_index += samples_loaded;

		return samples_loaded;
	}

	return 0;
}



//-----------------------------------------------------------------------------
// Purpose: Seek to a new position in the file
//			NOTE: In most cases, only call this once, and call it before playing
//			any data.
// Input  : newPosition - new position in the sample clocks of this sample
//-----------------------------------------------------------------------------
void CAudioMixerWaveMP3::SetSampleStart( int newPosition )
{
	// UNDONE: Implement this?
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : delaySamples - 
//-----------------------------------------------------------------------------
void CAudioMixerWaveMP3::SetStartupDelaySamples( int delaySamples )
{
	m_delaySamples = delaySamples;
}

//-----------------------------------------------------------------------------
// Purpose: Abstract factory function for MP3 mixers
// Input  : *data - wave data access object
//			channels - 
// Output : CAudioMixer
//-----------------------------------------------------------------------------
CAudioMixer *CreateMP3Mixer( IWaveData *data, int *pSampleRate )
{
	CAudioMixerWaveMP3 *pMixer = new CAudioMixerWaveMP3( data );
	if ( pMixer->IsValid() )
	{
		// pass the sample rate back just in time to save parsing the MP3 file twice to get sample rate
		if ( pSampleRate )
		{
			*pSampleRate = pMixer->GetStreamOutputRate();
		}
		return pMixer;
	}

	delete pMixer;
	return NULL;
}
