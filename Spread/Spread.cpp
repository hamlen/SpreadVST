#include <cmath>
#include <cstdlib>
#include <cstring>

#include "public.sdk/source/vst/vstaudioprocessoralgo.h"

#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/base/ibstream.h"
#include "base/source/fstreamer.h"

#include "Spread.h"
#include "SpreadController.h"

Spread::Spread(void)
{
	LOG("Spread constructor called.\n");
	setControllerClass(FUID(SpreadControllerUID));
	processSetup.maxSamplesPerBlock = kMaxInt32;
	LOG("Spread constructor exited.\n");
}

Spread::~Spread(void)
{
	LOG("Spread destructor called.\n");
	if (note_pool)
	{
		free(note_pool);
		note_pool = nullptr;
		pool_size = 0;
	}
	LOG("Spread destructor exited.\n");
}

tresult PLUGIN_API Spread::initialize(FUnknown* context)
{
	LOG("Spread::initialize called.\n");
	tresult result = AudioEffect::initialize(context);

	if (result != kResultOk)
	{
		LOG("Spread::initialize failed with code %d.\n", result);
		return result;
	}

	addEventInput(STR16("Event In"));
	addEventOutput(STR16("Event Out"));
	counter = 0;

	LOG("Spread::initialize exited normally.\n");
	return kResultOk;
}

tresult PLUGIN_API Spread::terminate()
{
	LOG("Spread::terminate called.\n");
	tresult result = AudioEffect::terminate();
	LOG("Spread::terminate exited with code %d.\n", result);
	return result;
}

void Spread::reset_distribution()
{
	counter = 0;
	rng_state = 1;
	roundrobin_channel = 0;
}

void Spread::reset_state()
{
	memset(held_notes, 0, sizeof(held_notes));
	if (note_pool && (pool_size > 0))
		memset(note_pool, 0, (size_t)pool_size * sizeof(*note_pool)); // all-zero 'next' links chain the slots in order
	free_list = 0;
	memset(cstate, 0, sizeof(cstate));
	soslocked[0] = soslocked[1] = 0;
	released_here[0] = released_here[1] = 0;
	sustain_pedal_down = false;
	sostenuto_pedal_down = false;
	reset_distribution();
}

tresult PLUGIN_API Spread::setActive(TBool state)
{
	LOG("Spread::setActive called.\n");
	tresult result = AudioEffect::setActive(state);
	reset_state();
	LOG("Spread::setActive exited with code %d.\n", result);
	return result;
}

tresult PLUGIN_API Spread::setIoMode(IoMode mode)
{
	LOG("Spread::setIoMode called and exited.\n");
	return kResultOk;
}

tresult PLUGIN_API Spread::setProcessing(TBool state)
{
	reset_distribution();
	initial_points_sent = false;
	LOG("Spread::setProcessing called and exited.\n");
	return kResultOk;
}

tresult PLUGIN_API Spread::setState(IBStream* s)
{
	LOG("Spread::setState called.\n");
	if (!s) return kResultFalse;

	IBStreamer streamer(s, kLittleEndian);
	unsigned char loaded_oc;
	int32 loaded_strat;

	if (!streamer.readUChar8(loaded_oc))
	{
		loaded_oc = 4;
		loaded_strat = kMinLoad;
	}
	else if (!streamer.readInt32(loaded_strat))
		loaded_strat = kMinLoad;

	if ((loaded_oc > 16) || (loaded_strat < 0) || (loaded_strat >= kNumStrategies))
		return kResultFalse;

	out_channels = loaded_oc;
	strategy = loaded_strat;
	reset_distribution();

	LOG("Spread::setState exited successfully.\n");
	return kResultOk;
}

tresult PLUGIN_API Spread::getState(IBStream* s)
{
	LOG("Spread::getState called.\n");
	if (!s) return kResultFalse;

	IBStreamer streamer(s, kLittleEndian);
	if (!streamer.writeUChar8(static_cast<unsigned char>(out_channels)) || !streamer.writeInt32(strategy))
	{
		LOG("Spread::getState failed due to streamer error.\n");
		return kResultFalse;
	}

	LOG("Spread::getState exited successfully.\n");
	return kResultOk;
}

tresult PLUGIN_API Spread::setupProcessing(ProcessSetup& newSetup)
{
	LOG("Spread::setupProcessing called.\n");
	processContextRequirements.flags = kNeedProjectTimeMusic | kNeedTempo;
	tresult result = AudioEffect::setupProcessing(newSetup);
	LOG("Spread::setupProcessing exited with code %d.\n", result);
	return result;
}

tresult PLUGIN_API Spread::canProcessSampleSize(int32 symbolicSampleSize)
{
	LOG("Spread::canProcessSapmleSize called with arg %d and exited.\n", symbolicSampleSize);
	return (symbolicSampleSize == kSample32 || symbolicSampleSize == kSample64) ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API Spread::getRoutingInfo(RoutingInfo& inInfo, RoutingInfo& outInfo)
{
	LOG("Spread::getRoutingInfo called.\n");
	if (inInfo.mediaType == kEvent && inInfo.busIndex == 0)
	{
		outInfo = inInfo;
		LOG("Spread::getRoutingInfo exited with success.\n");
		return kResultOk;
	}
	else
	{
		LOG("Spread::getRoutingInfo exited with failure.\n");
		return kResultFalse;
	}
}

static inline ParamValue normalize(int32 value, int32 max_value)
{
	return (value <= 0) ? 0.0 : (value >= max_value) ? 1.0 : (((ParamValue)value + 0.5) / (ParamValue)(max_value + 1));
}

static inline int32 discretize(ParamValue value, int32 max_value)
{
	const int32 discrete = (int32)(value * (ParamValue)(max_value + 1));
	return (discrete <= 0) ? 0 : (discrete >= max_value) ? max_value : discrete;
}

uint32 Spread::next_random()
{
	// Simple PRNG: xorshift32
	uint32 x = rng_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

inline note_pool_index Spread::get_next(pitch_or_index poi)
{
	return PoI_IS_PITCH(poi) ? (held_notes[PITCH_OF_PoI(poi)] - 1) : (poi + 1 + note_pool[poi].next);
}

inline void Spread::set_next(pitch_or_index poi, note_pool_index j)
{
	if (PoI_IS_PITCH(poi))
		held_notes[PITCH_OF_PoI(poi)] = static_cast<note_pool_index>(j + 1);
	else
		note_pool[poi].next = static_cast<note_pool_index>(j - (poi + 1));
}

int16 Spread::delete_next(int32 pitch, pitch_or_index poi, int32* noteId)
{
	note_pool_index j = get_next(poi);
	if ((j < 0) || (j >= pool_size))
		return -1;

	int16 out_channel = note_pool[j].io_channels & 0xF;
	if (cstate[out_channel].load > 0)
		--cstate[out_channel].load;
	if (out_channel < out_channels)
	{
		if (sustain_pedal_down)
			++cstate[out_channel].susload;
		else if ((pitch >= 0) && (pitch < 128) && (soslocked[pitch / 64] & (1ULL << (pitch % 64))))
			++cstate[out_channel].sosload;
	}

	if (noteId)
		*noteId = note_pool[j].noteId;

	set_next(poi, get_next(j));
	set_next(j, free_list);
	free_list = j;

	return out_channel;
}

int16 Spread::outchannel_of_note(bool delete_it, int16 pitch, int32 noteId, int16 in_channel)
{
	for (bool useNoteIds : {true, false})
	{
		pitch_or_index prev = PITCH_TO_PoI(pitch);
		for (note_pool_index i = get_next(prev); (0 <= i) && (i < pool_size); i = get_next((prev = i)))
		{
			const bool id_ok = useNoteIds ? (note_pool[i].noteId == noteId) : ((note_pool[i].noteId == -1) || (noteId == -1));
			if (id_ok && ((note_pool[i].io_channels >> 4) == in_channel))
				return delete_it ? delete_next(pitch, prev, nullptr) : static_cast<int16>(note_pool[i].io_channels & 0xF);
		}
	}
	return -1;
}

tresult Spread::emergency_evict(IEventList* events_out, const Event& note_on_event)
{
	if (!events_out) return kResultFalse;

	int16 held_pitch = -1;
	for (int16 pitch = 0; pitch < 128; ++pitch)
	{
		const note_pool_index i = get_next(PITCH_TO_PoI(pitch));
		if (i >= 0)
		{
			if (get_next(i) >= 0)
			{
				held_pitch = pitch;
				break;
			}
			else if (held_pitch < 0)
				held_pitch = pitch;
		}
	}
	if (held_pitch < 0)
		return kResultFalse;
	const note_pool_index victim = get_next(PITCH_TO_PoI(held_pitch));
	if ((victim < 0) || (victim >= pool_size))
		return kResultFalse;

	Event evt = {};
	evt.sampleOffset = note_on_event.sampleOffset;
	evt.ppqPosition = note_on_event.ppqPosition;
	evt.type = Event::kNoteOffEvent;
	evt.noteOff.channel = static_cast<int16>(note_pool[victim].io_channels & 0xF);
	evt.noteOff.noteId = note_pool[victim].noteId;
	evt.noteOff.pitch = held_pitch;
	evt.noteOff.velocity = 1.F;
	if (events_out->addEvent(evt) != kResultOk)
		return kResultFalse;

	// Forget the victim only when addEvent succeeds.
	delete_next(held_pitch, PITCH_TO_PoI(held_pitch), nullptr);
	return kResultOk;
}

tresult Spread::add_note(const Event& note_on_event, int16 out_channel, IEventList* events_out)
{
	if (free_list >= pool_size)
	{
		if (static_cast<uint32>(pool_size) >= max_held_notes)
		{
			if (emergency_evict(events_out, note_on_event) != kResultOk)
				return kResultFalse;
		}
		else
		{
			free_list = pool_size;
			uint32 new_size = (pool_size <= 0) ? initial_note_pool_size : (static_cast<uint32>(pool_size) * 2);
			if (new_size > max_held_notes)
				new_size = max_held_notes;
			pool_size = static_cast<note_pool_index>(new_size);
			note_in_record* const new_pool = (note_in_record*)realloc(note_pool, pool_size * sizeof(*note_pool));
			if (new_pool)
			{
				note_pool = new_pool;
				memset(note_pool + free_list, 0, ((size_t)pool_size - (size_t)free_list) * sizeof(*note_pool));
			}
			else
			{
				pool_size = free_list;
				if (emergency_evict(events_out, note_on_event) != kResultOk)
					return kResultFalse;
			}
		}
	}

	const note_pool_index slot = free_list;
	if (slot >= pool_size)
		return kResultFalse;
	free_list = get_next(free_list);
	note_pool[slot].noteId = note_on_event.noteOn.noteId;
	note_pool[slot].io_channels = static_cast<uint8>((note_on_event.noteOn.channel << 4) | out_channel);
	set_next(slot, -1);

	for (pitch_or_index poi = PITCH_TO_PoI(note_on_event.noteOn.pitch), next = get_next(poi); ; next = get_next((poi = next)))
	{
		if (next < 0)
		{
			set_next(poi, slot);
			break;
		}
	}

	++cstate[out_channel].load;

	return kResultOk;
}

void Spread::set_outchannels(IEventList* events_out, int16 new_oc, int32 offset)
{
	// clear sustain-load counters for channels dropped from the output spread
	for (int16 c = new_oc; c < out_channels; ++c)
		cstate[c].susload = cstate[c].sosload = 0;

	if (sustain_pedal_down)
	{
		if (events_out)
		{
			Event e = {};
			e.type = Event::EventTypes::kLegacyMIDICCOutEvent;
			e.sampleOffset = offset;
			e.midiCCOut.controlNumber = kCtrlSustainOnOff;

			// send pedal-off to channels dropped from the output spread
			for (int16 c = new_oc; c < out_channels; ++c)
			{
				e.midiCCOut.channel = static_cast<int8>(c);
				events_out->addEvent(e);
			}

			// send pedal-on to channels added to the output spread
			e.midiCCOut.value = 127;
			for (int16 c = out_channels; c < new_oc; ++c)
			{
				e.midiCCOut.channel = static_cast<int8>(c);
				events_out->addEvent(e);
			}
		}
	}
	out_channels = new_oc;
}

void Spread::broadcast_event(IEventList* events_out, uint8 cc, uint8 value, int32 offset)
{
	if (events_out)
	{
		Event e = {};
		e.type = Event::EventTypes::kLegacyMIDICCOutEvent;
		e.sampleOffset = offset;
		e.midiCCOut.controlNumber = cc;
		e.midiCCOut.value = value;
		for (int16 c = 0; c < out_channels; ++c)
		{
			e.midiCCOut.channel = static_cast<int8>(c);
			events_out->addEvent(e);
		}
	}
}

void Spread::press_sustain_pedal(IEventList* events_out, int32 offset)
{
	if (!sustain_pedal_down)
	{
		sustain_pedal_down = true;
		broadcast_event(events_out, kCtrlSustainOnOff, 127, offset);
	}
}

void Spread::release_sustain_pedal(IEventList* events_out, int32 offset)
{
	if (sustain_pedal_down)
	{
		sustain_pedal_down = false;
		for (int16 c = 0; c < 16; ++c)
			cstate[c].susload = 0;
		broadcast_event(events_out, kCtrlSustainOnOff, 0, offset);
	}
}

void Spread::press_sostenuto_pedal(IEventList* events_out, int32 offset)
{
	if (!sostenuto_pedal_down)
	{
		sostenuto_pedal_down = true;
		broadcast_event(events_out, kCtrlSustenutoOnOff, 127, offset);
	}

	for (int32 pitch = 0; pitch < 128; ++pitch)
	{
		if (held_notes[pitch])
			soslocked[pitch / 64] |= 1ULL << (pitch % 64);
	}
}

void Spread::release_sostenuto_pedal(IEventList* events_out, int32 offset)
{
	if (sostenuto_pedal_down)
	{
		sostenuto_pedal_down = false;
		broadcast_event(events_out, kCtrlSustenutoOnOff, 0, offset);
	}

	soslocked[0] = soslocked[1] = 0;
	for (int16 c = 0; c < 16; ++c)
		cstate[c].sosload = 0;
}

tresult Spread::note_on(IEventList* events_out, Event& evt)
{
	if (!events_out) return kResultOk; // nowhere to send, so safely drop it

	const int16 in_channel = evt.noteOn.channel;
	const int16 pitch = evt.noteOn.pitch;
	if ((0 <= in_channel) && (in_channel < 16) && (0 <= pitch) && (pitch < 128))
	{
		int16 out_channel = in_channel;
		const uint64 pitch_bit = 1ULL << (pitch % 64);
		if ((released_here[pitch / 64] & pitch_bit) && ((released_io[pitch] >> 4) == in_channel))
		{
			// This note-on was released by a _concurrent_ note-off, which is temporally ambiguous:
			// it might be a retriggered note (off then on) or a very short note (on then off).
			// Since we cannot distinguish, we always send such a note-on to the same channel,
			// preserving the channel's load and passing the ambiguity downstream.
			// The distribution strategy is not consulted, so its state does not advance.
			out_channel = static_cast<int16>(released_io[pitch] & 0xF);
			released_here[pitch / 64] &= ~pitch_bit;
		}
		else if (!bypass && (out_channels > 0))
		{
			switch (strategy)
			{
				case kMinLoad:
				{
					uint32 lowest_load = UINT32_MAX;
					uint32 tally = 0;
					++counter;
					for (int16 i = 0; i < out_channels; ++i)
					{
						const uint32 this_load = cstate[i].load + cstate[i].susload + cstate[i].sosload;
						if (this_load < lowest_load)
						{
							out_channel = i;
							lowest_load = this_load;
							tally = 1;
						}
						else if (this_load == lowest_load)
						{
							if (counter % ++tally == 0)
								out_channel = i;
						}
					}
				}
				break;

				case kRoundRobin:
				{
					if (roundrobin_channel >= out_channels)
						roundrobin_channel = 0;
					out_channel = roundrobin_channel;
					++roundrobin_channel;
				}
				break;

				case kRandom:
				{
					const uint32 n = static_cast<uint32>(out_channels);
					const uint32 limit = UINT32_MAX - UINT32_MAX % n;
					uint32 r;
					do
					{
						r = next_random();
					} while (r >= limit);
					out_channel = static_cast<int16>(r % n);
				}
				break;
			}
		}

		// A new note on a pitch with no tracked notes is not held by an earlier sostenuto press.
		if (!held_notes[pitch])
			soslocked[pitch / 64] &= ~(1ULL << (pitch % 64));

		if (add_note(evt, out_channel, events_out) != kResultOk)
			return kResultFalse;

		evt.noteOn.channel = out_channel;
		if (events_out->addEvent(evt) != kResultOk)
			return kResultFalse;
	}
	return kResultOk;
}

void Spread::note_off(IEventList* events_out, Event& evt)
{
	const int16 in_channel = evt.noteOff.channel;
	const int16 pitch = evt.noteOff.pitch;
	if ((0 <= in_channel) && (in_channel < 16) && (0 <= pitch) && (pitch < 128))
	{
		const int16 out_channel = outchannel_of_note(true, pitch, evt.noteOff.noteId, in_channel);
		if (out_channel >= 0)
		{
			// Remember where this note was, in case a note-on for the same pitch follows at the same sample offset.
			released_here[pitch / 64] |= 1ULL << (pitch % 64);
			released_io[pitch] = static_cast<uint8>((in_channel << 4) | out_channel);

			evt.noteOff.channel = out_channel;
			if (events_out)
				events_out->addEvent(evt);
		}
		// Note-off without preceding note-on is ignored.
	}
}

void Spread::polypressure(IEventList* events_out, Event& evt)
{
	int16 in_channel = evt.polyPressure.channel;
	int16 pitch = evt.polyPressure.pitch;
	if (events_out && (0 <= in_channel) && (in_channel < 16) && (0 <= pitch) && (pitch < 128))
	{
		int16 out_channel = outchannel_of_note(false, pitch, evt.polyPressure.noteId, in_channel);
		if (out_channel >= 0)
		{
			evt.polyPressure.channel = out_channel;
			events_out->addEvent(evt);
		}
		// Poly-pressure without preceding note-on is ignored.
	}
}

void Spread::release_all(IEventList* events_out, int32 offset, TQuarterNotes pos, uint8 cc)
{
	if (events_out)
	{
		Event evt = {};
		evt.sampleOffset = offset;
		evt.ppqPosition = pos;
		evt.type = Event::kNoteOffEvent;
		evt.noteOff.velocity = 1.;

		for (int16 pitch = 0; pitch < 128; ++pitch)
		{
			evt.noteOff.pitch = pitch;
			for (;;)
			{
				evt.noteOff.channel = delete_next(pitch, PITCH_TO_PoI(pitch), &evt.noteOff.noteId);
				if (evt.noteOff.channel >= 0)
					events_out->addEvent(evt);
				else
					break;
			}
		}

		evt.type = Event::kLegacyMIDICCOutEvent;
		evt.midiCCOut.controlNumber = cc;
		evt.midiCCOut.value = evt.midiCCOut.value2 = 0;
		const int16 n = (out_channels <= 0) ? 16 : out_channels;
		for (int16 c = 0; c < n; ++c)
		{
			evt.midiCCOut.channel = static_cast<int8>(c);
			events_out->addEvent(evt);
		}
	}
}

static tresult set_parameter(IParameterChanges* params_out, IParamValueQueue*& queue, ParamID id, int32 offset, ParamValue value)
{
	if (params_out)
	{
		int32 dummy;
		if (!queue)
			queue = params_out->addParameterData(id, dummy);
		if (queue)
			return queue->addPoint(offset, value, dummy);
	}
	return kResultFalse;
}

static inline void silence_audio_outputs(const ProcessData& data)
{
	if (!data.outputs) return;

	const bool is32bit = (data.symbolicSampleSize == kSample32);
	const bool is64bit = (data.symbolicSampleSize == kSample64);
	const size_t buffersize = static_cast<size_t>(((data.numSamples >= 0) ? data.numSamples : 0) * (is32bit ? sizeof(Sample32) : sizeof(Sample64)));
	for (int32 i = 0; i < data.numOutputs; ++i)
	{
		AudioBusBuffers& bus = data.outputs[i];
		const int32 n = (bus.numChannels > 64) ? 64 : bus.numChannels;
		if ((buffersize > 0) && (n > 0))
		{
			if ((is32bit && bus.channelBuffers32) || (is64bit && bus.channelBuffers64))
			{
				for (int32 j = 0; j < n; ++j)
				{
					if (void* const buffer = is32bit ? static_cast<void*>(bus.channelBuffers32[j]) : static_cast<void*>(bus.channelBuffers64[j]))
						memset(buffer, 0, buffersize);
				}
			}
		}
		bus.silenceFlags = (n <= 0) ? 0ULL : (n >= 64) ? ~0ULL : ((1ULL << n) - 1ULL);
	}
}

tresult PLUGIN_API Spread::process(ProcessData& data)
{
	if (data.numSamples < 0) return kResultFalse;

	// We shouldn't be asked for audio output, but process it anyway (emit silence) to accommodate uncompliant hosts.
	silence_audio_outputs(data);

	IParameterChanges* params_in = data.inputParameterChanges;
	IParameterChanges* params_out = data.outputParameterChanges;
	IEventList* events_in = data.inputEvents;
	IEventList* events_out = data.outputEvents;

	int32 numEvents = events_in ? events_in->getEventCount() : 0;
	int32 numParamChanges[kNumParams] = {};
	IParamValueQueue* paramQueue[kNumParams] = {};
	if (params_in)
	{
		const int32 numParamsChanged = params_in->getParameterCount();

		for (int32 i = 0; i < numParamsChanged; ++i)
		{
			if (IParamValueQueue* q = params_in->getParameterData(i))
			{
				const ParamID id = q->getParameterId();
				if (id < kNumParams)
				{
					paramQueue[id] = q;
					numParamChanges[id] = q->getPointCount();
				}
			}
		}
	}

	IParamValueQueue* out_queue[kNumParams] = {};
	if (params_out)
	{
		const int32 numOutQueues = params_out->getParameterCount();

		for (int32 i = 0; i < numOutQueues; ++i)
		{
			if (IParamValueQueue* q = params_out->getParameterData(i))
			{
				const ParamID id = q->getParameterId();
				if (id < kNumParams)
					out_queue[id] = q;
			}
		}
	}

	const int32 lastValidOffset = (data.numSamples > 0) ? (data.numSamples - 1) : 0;
	int32 prevOffset = -1;
	TQuarterNotes lastPos = 0.;
	int32 pindex[kNumParams] = {};
	int32 eindex = 0;
	for (;;)
	{
		int32 nextSampleOffset = kMaxInt32;
		int32 nextId = -1;

		Event evt = {};
		if (eindex < numEvents)
		{
			if (events_in->getEvent(eindex, evt) == kResultOk)
			{
				nextSampleOffset = evt.sampleOffset;
				nextId = kNumParams + 1;
			}
			else
			{
				++eindex;
				continue;
			}
		}

		ParamValue value = 0.;
		for (int32 i = 0; i < static_cast<int32>(kNumParams); ++i)
		{
			while (pindex[i] < numParamChanges[i])
			{
				ParamValue v = 0.;
				int32 o = 0;
				if (paramQueue[i]->getPoint(pindex[i], o, v) != kResultOk)
				{
					pindex[i] = numParamChanges[i]; // unreadable queue: ignore its remaining points
					break;
				}
				if (!std::isfinite(v))
				{
					++pindex[i]; // ignore NaN/infinite values
					continue;
				}

				// At equal offsets, events are processed before parameter changes.
				if ((nextId < 0) || (o < nextSampleOffset))
				{
					nextSampleOffset = o;
					value = v;
					nextId = i;
				}
				break;
			}
		}

		if (nextId < 0)
		{
			// no more note events or parameter changes
			break;
		}

		if (value < 0.) value = 0.; else if (value > 1.) value = 1.;

		int32 outOffset = nextSampleOffset;
		if (outOffset < 0) outOffset = 0;
		if (outOffset > lastValidOffset) outOffset = lastValidOffset;
		if (outOffset != prevOffset)
		{
			released_here[0] = released_here[1] = 0;
			prevOffset = outOffset;
		}

		if (nextId < static_cast<int32>(kNumParams))
		{
			switch (nextId)
			{
			case kOutChannels: // number of output channels changed
				set_outchannels(events_out, static_cast<int16>(discretize(value, 16)), outOffset);
				break;

			case kStrategy: // note distribution strategy changed
				strategy = discretize(value, kNumStrategies - 1);
				break;

			case kSustain: // sustain pedal changed
				if (value > 0.)
					press_sustain_pedal(events_out, outOffset);
				else
					release_sustain_pedal(events_out, outOffset);
				break;

			case kSostenuto: // sostenuto pedal changed
				if (value > 0.)
					press_sostenuto_pedal(events_out, outOffset);
				else
					release_sostenuto_pedal(events_out, outOffset);
				break;

			case kMuteAll: // release and un-sustain all notes
				if (value < 0.5)
				{
					release_all(events_out, outOffset, lastPos, kCtrlAllSoundsOff);
					reset_distribution();
					for (int16 channel = 0; channel < 16; ++channel)
						cstate[channel].susload = cstate[channel].sosload = 0;
					const int32 muteOffset = (outOffset < lastValidOffset) ? (outOffset + 1) : lastValidOffset;
					set_parameter(params_out, out_queue[kMuteAll], kMuteAll, muteOffset, 1.);
				}
				break;

			case kReleaseAll: // release all notes without un-sustaining
				if (value < 0.5)
				{
					release_all(events_out, outOffset, lastPos, kCtrlAllNotesOff);
					reset_distribution();
					const int32 releaseOffset = (outOffset < lastValidOffset) ? (outOffset + 1) : lastValidOffset;
					set_parameter(params_out, out_queue[kReleaseAll], kReleaseAll, releaseOffset, 1.);
				}
				break;

			case kBypass: // bypass mode preserves channel without remapping
				bypass = (value >= 0.5);
				break;
			}
			++pindex[nextId];
		}
		else
		{
			// MIDI event
			evt.sampleOffset = outOffset;
			if (std::isfinite(evt.ppqPosition))
				lastPos = evt.ppqPosition;

			switch (evt.type)
			{
			case Event::kNoteOnEvent:
				note_on(events_out, evt); // on failure, note is dropped
				break;
			case Event::kNoteOffEvent:
				note_off(events_out, evt);
				break;
			case Event::kPolyPressureEvent:
				polypressure(events_out, evt);
				break;
			case Event::kNoteExpressionValueEvent:
			case Event::kNoteExpressionTextEvent:
				// Note expression events have no channel, so just re-broadcast them.
				if (events_out)
					events_out->addEvent(evt);
				break;
			default:
				break;
			}
			++eindex;
		}
	}

	// Send initial parameter values to help hosts sync them with the VST
	if (!initial_points_sent && params_out)
	{
		initial_points_sent = true;
		const ParamValue default_values[kNumParams] = {
			normalize(out_channels, 16),			// kOutChannels
			normalize(strategy, kNumStrategies - 1),// kStrategy
			sustain_pedal_down ? 1. : 0.,			// kSustainPedal
			sostenuto_pedal_down ? 1. : 0.,			// kSostenutoPedal
			1.,										// kMuteAll (0=on, 1=off as per MIDI standard)
			1.,										// kReleaseAll (0=on, 1=off as per MIDI standard)
			bypass ? 1. : 0.,						// kBypass
		};
		for (ParamID i = 0; i < kNumParams; ++i)
		{
			if (!out_queue[i] || out_queue[i]->getPointCount() <= 0)
			{
				if (set_parameter(params_out, out_queue[i], i, 0, default_values[i]) != kResultTrue)
					initial_points_sent = false;
			}
		}
	}

	return kResultOk;
}
