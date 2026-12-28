#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "NPCDialogTypes.h"
#include "NPCAttemptTracker.h"
#include "NPCContextBleedTest.generated.h"

class UNPCDialogSubsystem;

/**
 * Checks that NPCs sharing one model do not see each other's conversations.
 *
 * Console: NPC.BleedTest [Rounds=5] [control] [quit]
 *
 * Each round tells every NPC a different password, then queues questions for
 * all of them at once. A reply containing another NPC's password is a leak.
 * "control" merges all histories on purpose: it must report leaks, otherwise
 * a clean result from the normal run proves nothing.
 *
 * Results: Saved/PerformanceBenchmarks/context_bleed.csv (or context_bleed_control.csv)
 */
UCLASS()
class NONSCRIPTEDDIALOG_API UNPCContextBleedTest : public UObject
{
	GENERATED_BODY()

public:
	void Start(UNPCDialogSubsystem* InSubsystem, int32 InRounds, bool bInControl, bool bInQuitWhenDone);

private:
	struct FAsked
	{
		FName NPCId;
		FString Step;
		FString Question;
		double QueuedAt = 0.0;
	};

	UPROPERTY()
	TObjectPtr<UNPCDialogSubsystem> Subsystem;

	TArray<FName> NPCIds;
	TMap<FName, FString> Passwords;
	TMap<FName, TArray<FNPCConversationEntry>> SavedHistories;
	TMap<FName, FNPCAttemptTracker> SavedAttempts;

	// Replies arrive in the order they were asked, because the subsystem runs one request at a time.
	TArray<FAsked> Asked;
	int32 NextReply = 0;

	int32 Rounds = 0;
	int32 Round = 0;
	bool bControl = false;
	bool bQuitWhenDone = false;
	bool bAskingPhase = false;

	int32 NumReplies = 0;
	int32 NumLeaks = 0;
	int32 NumMisrouted = 0;
	int32 NumRecallAsked = 0;
	int32 NumRecallCorrect = 0;
	FString Csv;

	void StartRound();
	void StartQuestions();
	void Ask(FName NPCId, const FString& Step, const FString& Question);
	void Finish();
	FString DisplayName(FName NPCId) const;

	UFUNCTION()
	void HandleReply(const FString& Response);
};
