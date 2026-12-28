#pragma once

#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Containers/Queue.h"
#include "NPCCharacterSheet.h"
#include "NPCDialogTypes.h"
#include "NPCAttemptTracker.h"
#include "LlamaSubsystem.h"
#include "NPCDialogSubsystem.generated.h"

/** Everything the subsystem needs to remember about one NPC. */
USTRUCT()
struct FNPCConversationState
{
	GENERATED_BODY()

	UPROPERTY()
	TObjectPtr<UNPCCharacterSheetAsset> CharacterSheetAsset = nullptr;

	// Built once when the NPC registers, since persona data doesn't change
	// mid-conversation - avoids re-formatting it on every single turn.
	UPROPERTY()
	FString CachedBaseSystemPrompt;

	UPROPERTY()
	TArray<FNPCConversationEntry> ConversationHistory;

	FNPCAttemptTracker AttemptTracker;

	// Lowered when a prompt turned out not to fit after all. See SelectHistoryForPrompt.
	float PromptBudgetScale = 1.0f;
};

/** What the model gets to see of earlier rounds of the question the player just repeated. */
enum class ENPCRepeatVisibility : uint8
{
	All,
	FirstAtEnd, // Only the first round, placed right before the repeat so the NPC can refer to it.
	None
};

/** One queued generation request, waiting its turn against the shared model. */
struct FPendingDialogueRequest
{
	FName NPCId;
	FString PlayerInput;
	FOnDialogResponse Callback;
};

/**
 * Game-instance-lifetime subsystem. All NPC context lives here, keyed by
 * NPCId, instead of scattered across per-actor components. NPC actors only
 * hold an ID and forward requests here.
 */
UCLASS()
class NONSCRIPTEDDIALOG_API UNPCDialogSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	// Binds to ULlamaSubsystem::OnResponseGenerated. Model loading itself is
	// triggered here too, since this is the first point anything needs it -
	// but the load call and the model instance both belong to ULlamaSubsystem.
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	/** Call once per NPC, e.g. from UNPCDialogueComponent::BeginPlay. Safe to call again (no-op if already registered). */
	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	void RegisterNPC(FName NPCId, UNPCCharacterSheetAsset* CharacterSheetAsset);

	/**
	 * Records the player's line for NPCId and enqueues a generation request.
	 * OnComplete fires with the generated text once this request reaches the
	 * front of the queue and the model finishes. Requests are processed one
	 * at a time in submission order, across ALL NPCs, since they share one model.
	 */
	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	void RequestGeneration(FName NPCId, const FString& PlayerInput, FOnDialogResponse OnComplete);

	/** Clears one NPC's history, e.g. when a conversation session ends. */
	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	void ResetConversation(FName NPCId);

	UFUNCTION(BlueprintPure, Category = "NPC|Dialogue")
	bool IsNPCRegistered(FName NPCId) const;

	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	void SaveConversation(FName NPCId);

	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	TArray<FNPCConversationEntry> GetConversationHistory(FName NPCId) const;

	void SaveHistoryToDisk(FName NPCId, const FNPCConversationState& State); 
	bool LoadHistoryFromDisk(FName NPCId, FNPCConversationState& OutState) const;

	// Keyed by NPCId only. Name and role are not unique, so using them would
	// let two NPCs read and overwrite each other's history.
	FString GetHistoryFilePath(FName NPCId) const;
	FString SanitizeForFilename(const FString& Input) const;

	/**
	 * Picks which lines of the history the model gets to see, oldest first.
	 *
	 * The full history is always kept and saved, but the model can only read a
	 * limited amount at once. When a prompt is too long the plugin drops the
	 * newest text, which is the player's question, and answers anyway. So the
	 * oldest lines are left out instead. The last line is always included.
	 *
	 * A small model copies what it said before, so an NPC that sees its own
	 * earlier replies to a repeated question keeps giving the same one. Repeats
	 * says which of those rounds it gets to see.
	 */
	static TArray<int32> SelectHistoryForPrompt(const TArray<FNPCConversationEntry>& History, int32 TokenBudget, ENPCRepeatVisibility Repeats = ENPCRepeatVisibility::All);

	/** Rough and on the high side: English is about 4 characters per token. */
	static int32 EstimateTokens(const FString& Text) { return Text.Len() / 3 + 8; }

	/** Ids of every NPC currently registered, in registration order. */
	UFUNCTION(BlueprintPure, Category = "NPC|Dialogue")
	TArray<FName> GetRegisteredNPCIds() const;

	const UNPCCharacterSheetAsset* GetCharacterSheet(FName NPCId) const;

	/** Swaps in a history and attempt counts without touching the save file. Used by the tests to run on a clean slate and restore afterwards. */
	void SetConversationHistory(FName NPCId, const TArray<FNPCConversationEntry>& History, const FNPCAttemptTracker& Attempts = FNPCAttemptTracker());

	FNPCAttemptTracker GetAttemptTracker(FName NPCId) const;

	/** How often the player already asked this NPC the same thing. */
	UFUNCTION(BlueprintPure, Category = "NPC|Dialogue")
	int32 GetAttemptCount(FName NPCId, const FString& PlayerLine) const;

	/** When off, attempts are still counted but the NPC is not told about them. The attempt test uses this as its control. */
	UFUNCTION(BlueprintCallable, Category = "NPC|Dialogue")
	void SetAttemptReactionsEnabled(bool bEnabled) { bAttemptReactionsEnabled = bEnabled; }

	/** While false, replies are not written to the save file or the speed log. */
	void SetAutoSaveEnabled(bool bEnabled) { bAutoSaveEnabled = bEnabled; }

	UFUNCTION(BlueprintCallable, Category = "NPC|Benchmark")
	void StartBenchmarkSweep(FName NPCId);

	UPROPERTY(BlueprintAssignable, Category = "NPC|Dialogue")
	FOnNPCTokenStreamed OnNPCTokenStreamed;

private:
	// Fixed battery run against every model, so results are directly comparable.
	TArray<FString> BenchmarkModelPaths = {
		TEXT("./qwen2.5-1.5b-instruct-q2_k.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q3_k_m.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q4_0.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q4_k_m.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q5_0.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q5_k_m.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q6_k.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-q8_0.gguf"),
		TEXT("./qwen2.5-1.5b-instruct-fp16.gguf"),
	};

	TArray<FString> BenchmarkPrompts = {
		TEXT("What do you sell?"),
		TEXT("Do you have any weapons?"),
		TEXT("How much does a sword cost?"),
		TEXT("Can you make something custom for me?"),
		TEXT("Thank you, goodbye."),
	};

	FName BenchmarkNPCId;
	int32 BenchmarkModelIndex = 0;
	int32 BenchmarkPromptIndex = 0;
	bool bBenchmarkRunning = false;

	// Bound to ULlamaSubsystem::OnModelLoaded - verify FModelNameSignature's
	// actual parameter type in LlamaDataTypes.h and adjust if needed.
	UFUNCTION()
	void HandleBenchmarkModelLoaded(const FString& ModelName);

	void LoadNextBenchmarkModel();
	void RunNextBenchmarkPrompt();

	UFUNCTION()
	void HandleBenchmarkPromptResponse(const FString& Response);

	// The context registry: single source of truth for every NPC's state.
	UPROPERTY()
	TMap<FName, FNPCConversationState> ContextRegistry;

	TQueue<FPendingDialogueRequest> PendingRequests;
	bool bIsGenerating = false;
	bool bAutoSaveEnabled = true;
	bool bAttemptReactionsEnabled = true;

	UPROPERTY()
	TObjectPtr<ULlamaSubsystem> LlamaModelInstance;

	// Which NPC's request is currently in flight against ULlamaSubsystem, and
	// the callback to fire when it completes. ULlamaSubsystem's own delegate
	// doesn't carry an NPC id, so we track this ourselves. This is safe because
	// bIsGenerating guarantees only one request is ever in flight at a time.
	FName CurrentGeneratingNPCId;
	FOnDialogResponse CurrentCallback;

	// Pops the next request (if any) and kicks off generation, provided
	// nothing else is currently running against the shared model.
	void ProcessNextRequest();

	// Builds persona + rolling history into the final prompt string for one NPC.
	FString BuildFullPromptForNPC(const FNPCConversationState& State) const;

	// Called once the model finishes; records the response, fires the
	// caller's callback, then advances the queue.
	void HandleGenerationComplete(FName NPCId, FString GeneratedText, FOnDialogResponse OriginalCallback);
	FString SanitizeGeneratedResponse(const FString& RawResponse) const;

	// Bound to ULlamaSubsystem::OnResponseGenerated. Double check this
	// signature against FOnResponseGeneratedSignature in LlamaDataTypes.h.
	UFUNCTION()
	void HandleLlamaResponseGenerated(const FString& Response);

	// Requests made before the model is ready stay queued until this fires.
	UFUNCTION()
	void HandleLlamaModelLoaded(const FString& ModelName);

	// Without this a failed generation would leave bIsGenerating set forever
	// and silence every NPC, because they all share one queue.
	UFUNCTION()
	void HandleLlamaError(const FString& ErrorMessage, int32 ErrorCode);

	double RequestStartTimeSeconds = 0.0;
	int32 CurrentGeneratedTokenCount = 0;

	UFUNCTION()
	void HandleLlamaTokenGenerated(const FString& Token);

	void LogPerformanceSample(FName NPCId, int32 TokenCount, double ElapsedSeconds) const;
	FString GetBenchmarkFilePath() const;
};
