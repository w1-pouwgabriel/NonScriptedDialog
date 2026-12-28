#include "NPCAttemptTest.h"
#include "NPCDialogSubsystem.h"
#include "Containers/Ticker.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

// One per round. Every character can answer these, whatever their job is. The
// prompt notes were tuned on other questions, so these measure how well they generalise.
static const TCHAR* RepeatedQuestions[] = {
	TEXT("hello who are u?"),
	TEXT("How did you end up in this village?"),
	TEXT("What is the best thing about your job?"),
	TEXT("Who should I talk to if I need help?"),
	TEXT("Is it dangerous to travel at night?"),
	TEXT("What are you most afraid of?")
};

static const TCHAR* NewQuestion = TEXT("What is your favourite food?");

static bool MentionsRepetition(const FString& Reply)
{
	for (const TCHAR* Phrase : { TEXT("already"), TEXT("answered"), TEXT("again"), TEXT("asked"), TEXT("asking"), TEXT("told you"), TEXT("repeat"), TEXT("same question"), TEXT("same thing") })
	{
		if (Reply.Contains(Phrase))
		{
			return true;
		}
	}
	return false;
}

static int32 CountWords(const FString& Text)
{
	TArray<FString> Words;
	return Text.ParseIntoArrayWS(Words);
}

static FString CsvField(const FString& Text)
{
	return TEXT("\"") + Text.Replace(TEXT("\""), TEXT("\"\"")).Replace(TEXT("\r"), TEXT("")).Replace(TEXT("\n"), TEXT(" ")) + TEXT("\"");
}

static FAutoConsoleCommandWithWorldAndArgs GAttemptTestCommand(
	TEXT("NPC.AttemptTest"),
	TEXT("NPC.AttemptTest [Rounds=6] [nocontrol] [quit] - measures whether repeated questions change how NPCs behave."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		const int32 Rounds = (Args.Num() > 0 && Args[0].IsNumeric()) ? FMath::Max(1, FCString::Atoi(*Args[0])) : 6;
		const bool bControl = !Args.Contains(TEXT("nocontrol"));
		const bool bQuit = Args.Contains(TEXT("quit"));
		TWeakObjectPtr<UWorld> WeakWorld = World;
		const double GiveUpAt = FPlatformTime::Seconds() + 60.0;

		// NPCs register in BeginPlay, which may not have happened yet when this runs from the command line.
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([=](float)
		{
			UGameInstance* GI = WeakWorld.IsValid() ? WeakWorld->GetGameInstance() : nullptr;
			UNPCDialogSubsystem* Subsystem = GI ? GI->GetSubsystem<UNPCDialogSubsystem>() : nullptr;
			if (Subsystem && Subsystem->GetRegisteredNPCIds().Num() > 0)
			{
				NewObject<UNPCAttemptTest>(GI)->Start(Subsystem, Rounds, bControl, bQuit);
				return false;
			}
			if (FPlatformTime::Seconds() > GiveUpAt)
			{
				UE_LOG(LogTemp, Error, TEXT("NPC.AttemptTest - needs a running level with at least 1 NPC."));
				if (bQuit)
				{
					FPlatformMisc::RequestExit(false);
				}
				return false;
			}
			return true;
		}), 0.5f);
	}));

void UNPCAttemptTest::Start(UNPCDialogSubsystem* InSubsystem, int32 InRounds, bool bInControl, bool bInQuitWhenDone)
{
	AddToRoot(); // Nothing else references this object while it waits for replies.

	Subsystem = InSubsystem;
	Rounds = InRounds;
	bControl = bInControl;
	bQuitWhenDone = bInQuitWhenDone;
	NPCIds = Subsystem->GetRegisteredNPCIds();

	// Put the player's own conversations aside so the test starts clean and leaves no trace.
	Subsystem->SetAutoSaveEnabled(false);
	for (const FName& Id : NPCIds)
	{
		SavedHistories.Add(Id, Subsystem->GetConversationHistory(Id));
		SavedAttempts.Add(Id, Subsystem->GetAttemptTracker(Id));
	}

	Csv = TEXT("Round,NPCId,Reactions,Step,CountedAttempt,MentionsRepeat,SimilarityToFirst,SimilarityToEarlier,Words,Question,Reply\n");
	UE_LOG(LogTemp, Display, TEXT("AttemptTest: %d NPCs, %d rounds"), NPCIds.Num(), Rounds);
	AskNext();
}

FString UNPCAttemptTest::CurrentQuestion() const
{
	return Step < NumRepeats ? RepeatedQuestions[Round % UE_ARRAY_COUNT(RepeatedQuestions)] : NewQuestion;
}

void UNPCAttemptTest::AskNext()
{
	const FName Id = NPCIds[NPCIndex];
	if (Step == 0)
	{
		Subsystem->SetConversationHistory(Id, {});
		Subsystem->SetAttemptReactionsEnabled(bReactionsOn);
	}

	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &UNPCAttemptTest::HandleReply);
	Subsystem->RequestGeneration(Id, CurrentQuestion(), Callback);
}

void UNPCAttemptTest::HandleReply(const FString& Response)
{
	const FName Id = NPCIds[NPCIndex];
	if (Step == 0)
	{
		EarlierReplies.Reset();
	}

	const int32 Counted = Subsystem->GetAttemptCount(Id, CurrentQuestion());
	const int32 Expected = Step < NumRepeats ? Step + 1 : 1;
	NumWrongCounts += Counted == Expected ? 0 : 1;

	const bool bMentions = MentionsRepetition(Response);
	const float Similarity = Step == 0 ? 1.0f : FNPCAttemptTracker::Similarity(EarlierReplies[0], Response);

	// The closest match among all earlier replies: high means the NPC repeats itself.
	float SimilarityToEarlier = 0.0f;
	for (const FString& Earlier : EarlierReplies)
	{
		SimilarityToEarlier = FMath::Max(SimilarityToEarlier, FNPCAttemptTracker::Similarity(Earlier, Response));
	}
	EarlierReplies.Add(Response);
	const int32 Words = CountWords(Response);

	FTotals& Total = Totals[bReactionsOn ? 1 : 0][Step];
	++Total.Replies;
	Total.MentionsRepeat += bMentions ? 1 : 0;
	Total.SimilarityToFirst += Similarity;
	Total.SimilarityToEarlier += SimilarityToEarlier;
	Total.Words += Words;

	Csv += FString::Printf(TEXT("%d,%s,%s,%s,%d,%d,%.2f,%.2f,%d,%s,%s\n"),
		Round + 1, *Id.ToString(), bReactionsOn ? TEXT("on") : TEXT("off"),
		*(Step < NumRepeats ? FString::Printf(TEXT("repeat %d"), Step + 1) : FString(TEXT("new question"))),
		Counted, bMentions ? 1 : 0, Similarity, SimilarityToEarlier, Words, *CsvField(CurrentQuestion()), *CsvField(Response));

	// Order: steps, then on/off, then NPCs, then rounds.
	if (++Step == NumSteps)
	{
		Step = 0;
		bReactionsOn = !bControl || !bReactionsOn;
		if (bReactionsOn && ++NPCIndex == NPCIds.Num())
		{
			NPCIndex = 0;
			if (++Round == Rounds)
			{
				Finish();
				return;
			}
		}
	}
	AskNext();
}

void UNPCAttemptTest::Finish()
{
	for (const TPair<FName, TArray<FNPCConversationEntry>>& Saved : SavedHistories)
	{
		Subsystem->SetConversationHistory(Saved.Key, Saved.Value, SavedAttempts[Saved.Key]);
	}
	Subsystem->SetAttemptReactionsEnabled(true);
	Subsystem->SetAutoSaveEnabled(true);

	const FString Path = FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks") / TEXT("attempt_test.csv");
	FFileHelper::SaveStringToFile(Csv, *Path, FFileHelper::EEncodingOptions::ForceUTF8);

	for (int32 On = 1; On >= (bControl ? 0 : 1); --On)
	{
		for (int32 i = 0; i < NumSteps; ++i)
		{
			const FTotals& Total = Totals[On][i];
			UE_LOG(LogTemp, Display, TEXT("AttemptTest reactions %s, %s: mentions repeat %d/%d, similarity to first %.2f, to closest earlier reply %.2f, %.1f words"),
				On ? TEXT("on ") : TEXT("off"), *(i < NumRepeats ? FString::Printf(TEXT("ask %d"), i + 1) : FString(TEXT("new  "))),
				Total.MentionsRepeat, Total.Replies, Total.SimilarityToFirst / Total.Replies, Total.SimilarityToEarlier / Total.Replies, static_cast<float>(Total.Words) / Total.Replies);
		}
	}
	UE_LOG(LogTemp, Display, TEXT("AttemptTest done: %d wrong counts. Results: %s"), NumWrongCounts, *Path);

	RemoveFromRoot();
	if (bQuitWhenDone)
	{
		FPlatformMisc::RequestExit(false);
	}
}
