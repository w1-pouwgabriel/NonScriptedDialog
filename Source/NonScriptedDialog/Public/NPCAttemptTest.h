#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "NPCDialogTypes.h"
#include "NPCAttemptTracker.h"
#include "NPCAttemptTest.generated.h"

class UNPCDialogSubsystem;

/**
 * Measures whether asking the same thing again changes how an NPC behaves.
 *
 * Console: NPC.AttemptTest [Rounds=6] [nocontrol] [quit]
 *
 * Every NPC is asked one question eight times, then a new question. This is
 * done twice from a clean slate: with attempt reactions on, and off (control).
 * The control still sees its own earlier answers in the history, so any
 * difference between the two comes from the attempt counter and not from chat
 * memory. The new question checks that the NPC only reacts to repetition.
 *
 * Results: Saved/PerformanceBenchmarks/attempt_test.csv
 */
UCLASS()
class NONSCRIPTEDDIALOG_API UNPCAttemptTest : public UObject
{
	GENERATED_BODY()

public:
	void Start(UNPCDialogSubsystem* InSubsystem, int32 InRounds, bool bInControl, bool bInQuitWhenDone);

private:
	static constexpr int32 NumRepeats = 8;
	static constexpr int32 NumSteps = NumRepeats + 1; // Plus the new question.

	struct FTotals
	{
		int32 Replies = 0;
		int32 MentionsRepeat = 0;
		int32 Words = 0;
		float SimilarityToFirst = 0.0f;
		float SimilarityToEarlier = 0.0f;
	};

	UPROPERTY()
	TObjectPtr<UNPCDialogSubsystem> Subsystem;

	TArray<FName> NPCIds;
	TMap<FName, TArray<FNPCConversationEntry>> SavedHistories;
	TMap<FName, FNPCAttemptTracker> SavedAttempts;

	int32 Rounds = 0;
	int32 Round = 0;
	int32 NPCIndex = 0;
	int32 Step = 0;
	bool bReactionsOn = true;
	bool bControl = true; // Also run with reactions off, which doubles the time.
	bool bQuitWhenDone = false;

	TArray<FString> EarlierReplies; // To the current question, by the current NPC.
	FTotals Totals[2][NumSteps]; // [reactions on][step]
	int32 NumWrongCounts = 0;
	FString Csv;

	FString CurrentQuestion() const;
	void AskNext();
	void Finish();

	UFUNCTION()
	void HandleReply(const FString& Response);
};
