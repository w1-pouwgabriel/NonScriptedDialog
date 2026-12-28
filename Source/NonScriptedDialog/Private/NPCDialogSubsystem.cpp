#include "NPCDialogSubsystem.h"
#include "Engine/Engine.h"
#include "LlamaSubsystem.h"
#include "Misc/FileHelper.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Dom/JsonObject.h"
#include "Algo/Reverse.h"

// Part of the model's context kept free for its reply.
static constexpr int32 ReservedReplyTokens = 512;

void UNPCDialogSubsystem::RegisterNPC(FName NPCId, UNPCCharacterSheetAsset* CharacterSheetAsset)
{
	if (const FNPCConversationState* Existing = ContextRegistry.Find(NPCId))
	{
		// Already registered - safe to call again from BeginPlay on level reload etc.
		// A different sheet means two NPCs were given the same id and would share one memory.
		if (Existing->CharacterSheetAsset != CharacterSheetAsset)
		{
			UE_LOG(LogTemp, Error, TEXT("RegisterNPC - id '%s' is already used by a different character. Give each NPC a unique NPCId."), *NPCId.ToString());
		}
		return;
	}

	if (!CharacterSheetAsset)
	{
		UE_LOG(LogTemp, Warning, TEXT("RegisterNPC called for '%s' with no CharacterSheetAsset."), *NPCId.ToString());
		return;
	}

	FNPCConversationState NewState;
	NewState.CharacterSheetAsset = CharacterSheetAsset;
	NewState.CachedBaseSystemPrompt = CharacterSheetAsset->BuildBaseSystemPrompt();

	LoadHistoryFromDisk(NPCId, NewState);
	ContextRegistry.Add(NPCId, MoveTemp(NewState));
}

void UNPCDialogSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	if (ULlamaSubsystem* Llama = GEngine->GetEngineSubsystem<ULlamaSubsystem>())
	{
		Llama->ModelParams.PathToModel = TEXT("./qwen2.5-1.5b-instruct-q8_0.gguf");
		Llama->ModelParams.SystemPrompt = TEXT("You are a helpful assistant.");
		Llama->OnModelLoaded.AddDynamic(this, &UNPCDialogSubsystem::HandleLlamaModelLoaded);
		Llama->OnError.AddDynamic(this, &UNPCDialogSubsystem::HandleLlamaError);
		Llama->ModelParams.StopSequences = { TEXT("\nPlayer:") };
		Llama->OnResponseGenerated.AddDynamic(this, &UNPCDialogSubsystem::HandleLlamaResponseGenerated);
		Llama->OnTokenGenerated.AddDynamic(this, &UNPCDialogSubsystem::HandleLlamaTokenGenerated);
		Llama->LoadModel();
	}
	else
	{
		UE_LOG(LogTemp, Error, TEXT("UNPCDialogSubsystem::Initialize - ULlamaSubsystem not found. Is the LlamaCore plugin enabled?"));
	}
}

void UNPCDialogSubsystem::Deinitialize()
{
	if (GEngine)
	{
		if (ULlamaSubsystem* Llama = GEngine->GetEngineSubsystem<ULlamaSubsystem>())
		{
			Llama->OnModelLoaded.RemoveDynamic(this, &UNPCDialogSubsystem::HandleLlamaModelLoaded);
			Llama->OnError.RemoveDynamic(this, &UNPCDialogSubsystem::HandleLlamaError);
			Llama->OnResponseGenerated.RemoveDynamic(this, &UNPCDialogSubsystem::HandleLlamaResponseGenerated);
			Llama->OnTokenGenerated.RemoveDynamic(this, &UNPCDialogSubsystem::HandleLlamaTokenGenerated);
			// Deliberately NOT calling Llama->UnloadModel() here - ULlamaSubsystem
			// is engine-scoped and may outlive this game instance (e.g. PIE
			// stop/start), so unloading is its own concern, not ours.
		}
	}

	Super::Deinitialize();
}

TArray<FName> UNPCDialogSubsystem::GetRegisteredNPCIds() const
{
	TArray<FName> Ids;
	ContextRegistry.GetKeys(Ids);
	return Ids;
}

const UNPCCharacterSheetAsset* UNPCDialogSubsystem::GetCharacterSheet(FName NPCId) const
{
	const FNPCConversationState* State = ContextRegistry.Find(NPCId);
	return State ? State->CharacterSheetAsset.Get() : nullptr;
}

void UNPCDialogSubsystem::SetConversationHistory(FName NPCId, const TArray<FNPCConversationEntry>& History, const FNPCAttemptTracker& Attempts)
{
	if (FNPCConversationState* State = ContextRegistry.Find(NPCId))
	{
		State->ConversationHistory = History;
		State->AttemptTracker = Attempts;
	}
}

FNPCAttemptTracker UNPCDialogSubsystem::GetAttemptTracker(FName NPCId) const
{
	const FNPCConversationState* State = ContextRegistry.Find(NPCId);
	return State ? State->AttemptTracker : FNPCAttemptTracker();
}

int32 UNPCDialogSubsystem::GetAttemptCount(FName NPCId, const FString& PlayerLine) const
{
	const FNPCConversationState* State = ContextRegistry.Find(NPCId);
	return State ? State->AttemptTracker.GetAttemptCount(PlayerLine) : 0;
}

bool UNPCDialogSubsystem::IsNPCRegistered(FName NPCId) const
{
	return ContextRegistry.Contains(NPCId);
}

FString UNPCDialogSubsystem::GetHistoryFilePath(FName NPCId) const
{
	return FPaths::ProjectSavedDir() / TEXT("NPCDialogueHistory") / (SanitizeForFilename(NPCId.ToString()) + TEXT(".json"));
}

void UNPCDialogSubsystem::SaveHistoryToDisk(FName NPCId, const FNPCConversationState& State)
{
	TArray<TSharedPtr<FJsonValue>> JsonArray;
	for (const FNPCConversationEntry& Entry : State.ConversationHistory)
	{
		TSharedPtr<FJsonObject> JsonEntry = MakeShared<FJsonObject>();
		JsonEntry->SetStringField(TEXT("speaker"), Entry.Speaker == ENPCDialogSpeaker::Player ? TEXT("Player") : TEXT("NPC"));
		JsonEntry->SetStringField(TEXT("text"), Entry.Text);
		JsonArray.Add(MakeShared<FJsonValueObject>(JsonEntry));
	}

	TArray<TSharedPtr<FJsonValue>> JsonAttempts;
	for (const FNPCAttempt& Attempt : State.AttemptTracker.Attempts)
	{
		TSharedPtr<FJsonObject> JsonAttempt = MakeShared<FJsonObject>();
		JsonAttempt->SetStringField(TEXT("question"), Attempt.Question);
		JsonAttempt->SetNumberField(TEXT("count"), Attempt.Count);
		JsonAttempts.Add(MakeShared<FJsonValueObject>(JsonAttempt));
	}

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetArrayField(TEXT("history"), JsonArray);
	Root->SetArrayField(TEXT("attempts"), JsonAttempts);

	FString OutputString;
	TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&OutputString);
	FJsonSerializer::Serialize(Root, Writer);

	const FString FilePath = GetHistoryFilePath(NPCId);
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(FilePath), true);
	FFileHelper::SaveStringToFile(OutputString, *FilePath);
}

bool UNPCDialogSubsystem::LoadHistoryFromDisk(FName NPCId, FNPCConversationState& OutState) const
{
	const FString FilePath = GetHistoryFilePath(NPCId);
	FString FileContents;
	if (!FFileHelper::LoadFileToString(FileContents, *FilePath))
	{
		return false; // No saved history yet for this NPC - not an error.
	}

	TSharedPtr<FJsonValue> Root;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(FileContents);
	if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
	{
		UE_LOG(LogTemp, Warning, TEXT("Failed to parse saved history for '%s' at %s"), *NPCId.ToString(), *FilePath);
		return false;
	}

	// Files from before the attempt counter are a bare array of lines.
	const TArray<TSharedPtr<FJsonValue>>* JsonHistory = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* JsonAttempts = nullptr;
	const TSharedPtr<FJsonObject>* RootObject = nullptr;
	if (Root->TryGetObject(RootObject))
	{
		(*RootObject)->TryGetArrayField(TEXT("history"), JsonHistory);
		(*RootObject)->TryGetArrayField(TEXT("attempts"), JsonAttempts);
	}
	else
	{
		Root->TryGetArray(JsonHistory);
	}

	OutState.AttemptTracker = FNPCAttemptTracker();
	if (JsonAttempts)
	{
		for (const TSharedPtr<FJsonValue>& Value : *JsonAttempts)
		{
			const TSharedPtr<FJsonObject>* JsonAttempt;
			FNPCAttempt Attempt;
			if (Value->TryGetObject(JsonAttempt)
				&& (*JsonAttempt)->TryGetStringField(TEXT("question"), Attempt.Question)
				&& (*JsonAttempt)->TryGetNumberField(TEXT("count"), Attempt.Count))
			{
				OutState.AttemptTracker.Attempts.Add(Attempt);
			}
		}
	}

	OutState.ConversationHistory.Empty();
	if (!JsonHistory)
	{
		return true;
	}
	for (const TSharedPtr<FJsonValue>& Value : *JsonHistory)
	{
		const TSharedPtr<FJsonObject>* JsonEntry;
		if (!Value->TryGetObject(JsonEntry))
		{
			continue;
		}

		FNPCConversationEntry Entry;
		FString SpeakerStr;
		(*JsonEntry)->TryGetStringField(TEXT("speaker"), SpeakerStr);
		Entry.Speaker = (SpeakerStr == TEXT("Player")) ? ENPCDialogSpeaker::Player : ENPCDialogSpeaker::NPC;
		(*JsonEntry)->TryGetStringField(TEXT("text"), Entry.Text);
		OutState.ConversationHistory.Add(Entry);
	}

	return true;
}

FString UNPCDialogSubsystem::SanitizeForFilename(const FString& Input) const
{
	FString Result = Input;
	Result.ReplaceInline(TEXT(" "), TEXT("_"));

	// Strip characters Windows doesn't allow in filenames.
	for (const TCHAR* Bad : { TEXT("\\"), TEXT("/"), TEXT(":"), TEXT("*"), TEXT("?"), TEXT("\""), TEXT("<"), TEXT(">"), TEXT("|") })
	{
		Result.ReplaceInline(Bad, TEXT(""));
	}

	return Result;
}

void UNPCDialogSubsystem::StartBenchmarkSweep(FName NPCId)
{
	if (!IsNPCRegistered(NPCId))
	{
		UE_LOG(LogTemp, Error, TEXT("StartBenchmarkSweep - NPC '%s' is not registered. Place/register it in the level first."), *NPCId.ToString());
		return;
	}

	if (bBenchmarkRunning)
	{
		UE_LOG(LogTemp, Warning, TEXT("StartBenchmarkSweep - a sweep is already running."));
		return;
	}

	ULlamaSubsystem* Llama = GEngine ? GEngine->GetEngineSubsystem<ULlamaSubsystem>() : nullptr;
	if (!Llama)
	{
		return;
	}

	bBenchmarkRunning = true;
	BenchmarkNPCId = NPCId;
	BenchmarkModelIndex = 0;

	Llama->OnModelLoaded.AddDynamic(this, &UNPCDialogSubsystem::HandleBenchmarkModelLoaded);

	UE_LOG(LogTemp, Log, TEXT("=== Starting benchmark sweep: %d models x %d prompts ==="), BenchmarkModelPaths.Num(), BenchmarkPrompts.Num());
	LoadNextBenchmarkModel();
}

void UNPCDialogSubsystem::LoadNextBenchmarkModel()
{
	ULlamaSubsystem* Llama = GEngine ? GEngine->GetEngineSubsystem<ULlamaSubsystem>() : nullptr;

	if (BenchmarkModelIndex >= BenchmarkModelPaths.Num())
	{
		UE_LOG(LogTemp, Log, TEXT("=== Benchmark sweep complete - results in %s ==="), *GetBenchmarkFilePath());

		if (Llama)
		{
			Llama->OnModelLoaded.RemoveDynamic(this, &UNPCDialogSubsystem::HandleBenchmarkModelLoaded);
		}
		bBenchmarkRunning = false;
		return;
	}

	if (!Llama)
	{
		bBenchmarkRunning = false;
		return;
	}

	// Explicitly free the previous model's memory before loading the next -
	// without this, memory pressure compounds across the sweep and eventually
	// tanks the engine's frame rate, which corrupts every timing measurement
	// taken from that point on (frame-rate-locked tick granularity).
	Llama->UnloadModel();
	GEngine->ForceGarbageCollection(true);

	const FString& NextModelPath = BenchmarkModelPaths[BenchmarkModelIndex];
	UE_LOG(LogTemp, Log, TEXT("--- Loading model %d/%d: %s ---"), BenchmarkModelIndex + 1, BenchmarkModelPaths.Num(), *NextModelPath);

	// Memory only: the sweep must not delete the player's saved conversation.
	SetConversationHistory(BenchmarkNPCId, {});

	Llama->ModelParams.PathToModel = NextModelPath;
	Llama->LoadModel(/*bForceReload=*/true);
}

void UNPCDialogSubsystem::HandleBenchmarkModelLoaded(const FString& ModelName)
{
	if (!bBenchmarkRunning)
	{
		return; // Ignore load events outside of an active sweep (e.g. normal gameplay model loads).
	}

	BenchmarkPromptIndex = 0;
	RunNextBenchmarkPrompt();
}

void UNPCDialogSubsystem::RunNextBenchmarkPrompt()
{
	if (BenchmarkPromptIndex >= BenchmarkPrompts.Num())
	{
		++BenchmarkModelIndex;
		LoadNextBenchmarkModel();
		return;
	}

	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &UNPCDialogSubsystem::HandleBenchmarkPromptResponse);
	RequestGeneration(BenchmarkNPCId, BenchmarkPrompts[BenchmarkPromptIndex], Callback);
}

void UNPCDialogSubsystem::HandleBenchmarkPromptResponse(const FString& Response)
{
	++BenchmarkPromptIndex;
	RunNextBenchmarkPrompt();
}

void UNPCDialogSubsystem::SaveConversation(FName NPCId)
{
	if (const FNPCConversationState* State = ContextRegistry.Find(NPCId))
	{
		SaveHistoryToDisk(NPCId, *State);
	}
}

TArray<FNPCConversationEntry> UNPCDialogSubsystem::GetConversationHistory(FName NPCId) const
{
	if (const FNPCConversationState* State = ContextRegistry.Find(NPCId))
	{
		return State->ConversationHistory;
	}

	return TArray<FNPCConversationEntry>();
}

void UNPCDialogSubsystem::RequestGeneration(FName NPCId, const FString& PlayerInput, FOnDialogResponse OnComplete)
{
	if (!ContextRegistry.Contains(NPCId))
	{
		UE_LOG(LogTemp, Warning, TEXT("RequestGeneration called for unregistered NPC '%s'."), *NPCId.ToString());
		return;
	}

	FPendingDialogueRequest Request;
	Request.NPCId = NPCId;
	Request.PlayerInput = PlayerInput;
	Request.Callback = OnComplete;
	PendingRequests.Enqueue(MoveTemp(Request));

	ProcessNextRequest();
}

void UNPCDialogSubsystem::ProcessNextRequest()
{
	if (bIsGenerating)
	{
		return; // Something is already running against the shared model - it'll call this again when done.
	}

	ULlamaSubsystem* Llama = GEngine ? GEngine->GetEngineSubsystem<ULlamaSubsystem>() : nullptr;
	if (!Llama || !Llama->IsModelLoaded())
	{
		return; // Stays queued - HandleLlamaModelLoaded calls this again once the model is ready.
	}

	FPendingDialogueRequest NextRequest;
	if (!PendingRequests.Dequeue(NextRequest))
	{
		return; // Nothing queued.
	}

	FNPCConversationState* State = ContextRegistry.Find(NextRequest.NPCId);
	if (!State)
	{
		// NPC was unregistered between request and processing - drop it and move on.
		ProcessNextRequest();
		return;
	}

	// Recorded here rather than when queued, so that a second line sent to the
	// same NPC cannot land in the history before the reply to the first.
	FNPCConversationEntry PlayerEntry;
	PlayerEntry.Speaker = ENPCDialogSpeaker::Player;
	PlayerEntry.Text = NextRequest.PlayerInput;
	State->ConversationHistory.Add(PlayerEntry);

	const int32 AttemptNumber = State->AttemptTracker.RegisterAttempt(NextRequest.PlayerInput);
	FString AttemptNote;
	if (bAttemptReactionsEnabled && State->CharacterSheetAsset)
	{
		const FNPCCharacterSheet& Sheet = State->CharacterSheetAsset->CharacterSheet;
		AttemptNote = FNPCAttemptTracker::BuildPromptNote(AttemptNumber, Sheet.CharacterName, FString::Join(Sheet.PersonalityTraits, TEXT(", ")));
	}
	UE_LOG(LogTemp, Log, TEXT("Attempt %d for NPC '%s': %s"), AttemptNumber, *NextRequest.NPCId.ToString(), *NextRequest.PlayerInput);

	// Mark as generating and remember which request is in flight, so
	// HandleLlamaResponseGenerated (which carries no NPC id of its own)
	// knows who the response belongs to and which callback to fire.
	bIsGenerating = true;
	CurrentGeneratingNPCId = NextRequest.NPCId;
	CurrentCallback = NextRequest.Callback;

	// Switched away from InsertRawPrompt - StopSequences doesn't appear to be
	// honored by the local backend, so raw completion had no way to stop
	// itself. Using InsertTemplatedPrompt instead means each turn is tagged
	// with a proper chat-template role, and the model's own trained
	// end-of-turn token (e.g. <|im_end|> for Qwen) stops generation - no
	// custom stop string required.
	Llama->ResetContextHistory(false);
	Llama->InsertTemplatedPrompt(State->CachedBaseSystemPrompt, EChatTemplateRole::System, false, false);

	const int32 HistoryBudget = Llama->ModelParams.MaxContextLength - ReservedReplyTokens
		- EstimateTokens(State->CachedBaseSystemPrompt) - EstimateTokens(AttemptNote);
	// The 2nd time the NPC reminds the player of its first answer. After that it
	// refuses, and seeing the answer only tempts the model to give it again.
	const bool bIsRepeat = !AttemptNote.IsEmpty();
	const ENPCRepeatVisibility Repeats = !bIsRepeat ? ENPCRepeatVisibility::All
		: AttemptNumber == 2 ? ENPCRepeatVisibility::FirstAtEnd
		: ENPCRepeatVisibility::None;
	const TArray<int32> EntriesToSend = SelectHistoryForPrompt(
		State->ConversationHistory, FMath::FloorToInt32(HistoryBudget * State->PromptBudgetScale), Repeats);

	const int32 LastIndex = State->ConversationHistory.Num() - 1;
	for (const int32 i : EntriesToSend)
	{
		const FNPCConversationEntry& Entry = State->ConversationHistory[i];
		const EChatTemplateRole Role = (Entry.Speaker == ENPCDialogSpeaker::Player)
			? EChatTemplateRole::User
			: EChatTemplateRole::Assistant;

		const bool bIsLastMessage = (i == LastIndex);
		const bool bNoteFollows = bIsLastMessage && !AttemptNote.IsEmpty();

		if (bIsLastMessage)
		{
			// Start the clock right as generation is triggered, not before -
			// this captures prompt reprocessing + decode time, i.e. what the
			// player actually waits for.
			RequestStartTimeSeconds = FPlatformTime::Seconds();
			CurrentGeneratedTokenCount = 0;
		}

		const bool bGenerateNow = bIsLastMessage && !bNoteFollows;

		// A small model answers any question it can see, even when told not to.
		// So for a repeated question the model only hears that it was asked again.
		// The history keeps the player's real words.
		const FString TextToSend = (bIsLastMessage && bIsRepeat) ? FString(TEXT("I'll ask you again.")) : Entry.Text;
		Llama->InsertTemplatedPrompt(TextToSend, Role, /*bAddAssistantBOS=*/bGenerateNow, /*bGenerateReply=*/bGenerateNow);

		if (bNoteFollows)
		{
			// Placed after the question instead of in the system prompt: a small
			// model follows the text closest to its reply best. It is never
			// stored in the history, so it only affects this one reply.
			Llama->InsertTemplatedPrompt(AttemptNote, EChatTemplateRole::System, /*bAddAssistantBOS=*/true, /*bGenerateReply=*/true);
		}
	}
};

void UNPCDialogSubsystem::HandleGenerationComplete(FName NPCId, FString GeneratedText, FOnDialogResponse OriginalCallback)
{
	if (FNPCConversationState* State = ContextRegistry.Find(NPCId))
	{
		FNPCConversationEntry Entry;
		Entry.Speaker = ENPCDialogSpeaker::NPC;
		Entry.Text = GeneratedText;
		State->ConversationHistory.Add(Entry);

		// Closing the chat window also saves, but the player may walk off to
		// another NPC before this reply is finished.
		if (bAutoSaveEnabled && !bBenchmarkRunning)
		{
			SaveHistoryToDisk(NPCId, *State);
		}
	}

	bIsGenerating = false;
	CurrentGeneratingNPCId = NAME_None;
	CurrentCallback = FOnDialogResponse();

	if (OriginalCallback.IsBound())
	{
		OriginalCallback.Execute(GeneratedText);
	}

	// More may have queued up while this one was running - advance immediately.
	ProcessNextRequest();
}

FString UNPCDialogSubsystem::SanitizeGeneratedResponse(const FString& RawResponse) const
{
	// Defensive backstop: even with a stop sequence configured on the model,
	// truncate anything past the point where the model starts hallucinating
	// the PLAYER'S side of the conversation - never store or forward that.
	int32 CutIndex = RawResponse.Find(TEXT("\nPlayer:"), ESearchCase::IgnoreCase);
	FString Result = (CutIndex != INDEX_NONE) ? RawResponse.Left(CutIndex) : RawResponse;

	Result = Result.TrimEnd();

	return Result;
}

void UNPCDialogSubsystem::HandleLlamaModelLoaded(const FString& ModelName)
{
	ProcessNextRequest();
}

void UNPCDialogSubsystem::HandleLlamaError(const FString& ErrorMessage, int32 ErrorCode)
{
	UE_LOG(LogTemp, Error, TEXT("Llama error %d (NPC '%s'): %s"), ErrorCode, *CurrentGeneratingNPCId.ToString(), *ErrorMessage);

	// Codes come from FLlamaInternal::Generate: 31 = context full, 32 = decode
	// failed. Only these end a generation without OnResponseGenerated. After
	// other errors a response still follows, so completing here as well would
	// credit that response to the next NPC in the queue.
	const bool bGenerationAborted = (ErrorCode == 31 || ErrorCode == 32);

	// 22 = the prompt itself did not fit. Send less next time instead of deleting history.
	if (bIsGenerating && (bGenerationAborted || ErrorCode == 22))
	{
		if (FNPCConversationState* State = ContextRegistry.Find(CurrentGeneratingNPCId))
		{
			State->PromptBudgetScale *= 0.5f;
		}
	}
	if (!bIsGenerating || !bGenerationAborted)
	{
		return;
	}

	const FName FailedNPCId = CurrentGeneratingNPCId;
	if (FNPCConversationState* State = ContextRegistry.Find(FailedNPCId))
	{
		State->AttemptTracker.UndoLastAttempt(); // The question was not answered, so asking again is fair.
	}
	HandleGenerationComplete(FailedNPCId, TEXT("Hm? Sorry, I lost my train of thought."), CurrentCallback);
}

void UNPCDialogSubsystem::HandleLlamaResponseGenerated(const FString& Response)
{
	if (!bIsGenerating)
	{
		return; // Not one of ours.
	}

	const double ElapsedSeconds = FPlatformTime::Seconds() - RequestStartTimeSeconds;
	if (bAutoSaveEnabled) // Off during tests, which would swamp the real measurements.
	{
		LogPerformanceSample(CurrentGeneratingNPCId, CurrentGeneratedTokenCount, ElapsedSeconds);
	}

	const FString CleanedResponse = SanitizeGeneratedResponse(Response);

	UE_LOG(LogTemp, Log, TEXT("NPC said: %s"), *CleanedResponse);
	HandleGenerationComplete(CurrentGeneratingNPCId, CleanedResponse, CurrentCallback);
}

FString UNPCDialogSubsystem::BuildFullPromptForNPC(const FNPCConversationState& State) const
{
	FString HistoryBlock;
	for (const FNPCConversationEntry& Entry : State.ConversationHistory)
	{
		const FString SpeakerLabel = (Entry.Speaker == ENPCDialogSpeaker::Player)
			? TEXT("Player")
			: (State.CharacterSheetAsset ? State.CharacterSheetAsset->CharacterSheet.CharacterName : TEXT("NPC"));

		HistoryBlock += FString::Printf(TEXT("%s: %s\n"), *SpeakerLabel, *Entry.Text);
	}

	return FString::Printf(
		TEXT("%s\n\nConversation so far:\n%s"),
		*State.CachedBaseSystemPrompt,
		*HistoryBlock
	);
}

TArray<int32> UNPCDialogSubsystem::SelectHistoryForPrompt(const TArray<FNPCConversationEntry>& History, int32 TokenBudget, ENPCRepeatVisibility Repeats)
{
	TArray<int32> Selected;
	if (History.Num() == 0)
	{
		return Selected;
	}

	TSet<int32> Hidden;
	int32 FirstRound = INDEX_NONE;
	if (Repeats != ENPCRepeatVisibility::All)
	{
		for (int32 i = 0; i < History.Num() - 1; ++i)
		{
			if (History[i].Speaker != ENPCDialogSpeaker::Player || !FNPCAttemptTracker::IsSameQuestion(History[i].Text, History.Last().Text))
			{
				continue;
			}
			Hidden.Add(i);
			if (History[i + 1].Speaker == ENPCDialogSpeaker::NPC)
			{
				Hidden.Add(i + 1);
				if (FirstRound == INDEX_NONE)
				{
					FirstRound = i;
				}
			}
		}
	}

	// Filled newest first, and reversed at the end.
	int32 TokensLeft = TokenBudget - EstimateTokens(History.Last().Text);
	Selected.Add(History.Num() - 1);
	if (Repeats == ENPCRepeatVisibility::FirstAtEnd && FirstRound != INDEX_NONE)
	{
		TokensLeft -= EstimateTokens(History[FirstRound].Text) + EstimateTokens(History[FirstRound + 1].Text);
		if (TokensLeft >= 0)
		{
			Selected.Append({ FirstRound + 1, FirstRound });
		}
	}
	for (int32 i = History.Num() - 2; i >= 0; --i)
	{
		if (Hidden.Contains(i))
		{
			continue;
		}
		TokensLeft -= EstimateTokens(History[i].Text);
		if (TokensLeft < 0)
		{
			break;
		}
		Selected.Add(i);
	}
	Algo::Reverse(Selected);
	return Selected;
}

void UNPCDialogSubsystem::ResetConversation(FName NPCId)
{
	if (FNPCConversationState* State = ContextRegistry.Find(NPCId))
	{
		State->ConversationHistory.Empty();
		State->AttemptTracker = FNPCAttemptTracker();
	}
	
	IFileManager::Get().Delete(*GetHistoryFilePath(NPCId));
}

void UNPCDialogSubsystem::HandleLlamaTokenGenerated(const FString& Token)
{
	//UE_LOG(LogTemp, Log, TEXT("Broadcasting token for NPC '%s': %s"), *CurrentGeneratingNPCId.ToString(), *Token); //Token is the entire word, not letter for letter
	OnNPCTokenStreamed.Broadcast(CurrentGeneratingNPCId, Token);
	++CurrentGeneratedTokenCount;
}

FString UNPCDialogSubsystem::GetBenchmarkFilePath() const
{
	return FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks") / TEXT("dialogue_benchmark.csv");
}

void UNPCDialogSubsystem::LogPerformanceSample(FName NPCId, int32 TokenCount, double ElapsedSeconds) const
{
	// Approximate throughput: total round-trip (prompt reprocessing + decode)
	// divided by tokens generated. This is the latency the player actually
	// feels, not a pure decode-only tps - cross-check against the plugin's
	// own "TGS - Generated N tokens" log line if you need decode-only speed.
	const double TokensPerSecond = (ElapsedSeconds > 0.0) ? (TokenCount / ElapsedSeconds) : 0.0;

	FString ModelPath = TEXT("unknown");
	if (GEngine)
	{
		if (ULlamaSubsystem* Llama = GEngine->GetEngineSubsystem<ULlamaSubsystem>())
		{
			ModelPath = Llama->ModelParams.PathToModel;
		}
	}

	const FString FilePath = GetBenchmarkFilePath();
	const bool bFileExists = FPaths::FileExists(FilePath);

	FString Line;
	if (!bFileExists)
	{
		Line += TEXT("Timestamp,NPCId,ModelPath,GeneratedTokens,ElapsedSeconds,TokensPerSecond\n");
	}

	Line += FString::Printf(
		TEXT("%s,%s,%s,%d,%.3f,%.2f\n"),
		*FDateTime::Now().ToString(),
		*NPCId.ToString(),
		*ModelPath,
		TokenCount,
		ElapsedSeconds,
		TokensPerSecond
	);

	IFileManager::Get().MakeDirectory(*FPaths::GetPath(FilePath), true);
	FFileHelper::SaveStringToFile(
		Line,
		*FilePath,
		FFileHelper::EEncodingOptions::AutoDetect,
		&IFileManager::Get(),
		FILEWRITE_Append
	);

	UE_LOG(LogTemp, Log, TEXT("Benchmark: %s - %d tokens in %.2fs (%.2f tok/s)"), *NPCId.ToString(), TokenCount, ElapsedSeconds, TokensPerSecond);
}