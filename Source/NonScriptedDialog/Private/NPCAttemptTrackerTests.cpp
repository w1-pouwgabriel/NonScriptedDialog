#include "Misc/AutomationTest.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Engine/GameInstance.h"
#include "NPCAttemptTracker.h"
#include "NPCDialogSubsystem.h"

#if WITH_DEV_AUTOMATION_TESTS

// Run with: Automation RunTests NonScriptedDialog

static constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNPCAttemptMatchingTest, "NonScriptedDialog.AttemptTracker.Matching", TestFlags)
bool FNPCAttemptMatchingTest::RunTest(const FString& Parameters)
{
	struct FPair { const TCHAR* A; const TCHAR* B; bool bSame; };
	const FPair Pairs[] = {
		{ TEXT("What do you sell?"), TEXT("what do you SELL"), true },
		{ TEXT("What do you sell?"), TEXT("Can you tell me what you're selling?"), true },
		{ TEXT("What happened at the old mine?"), TEXT("So what happened at the mine?"), true },
		{ TEXT("How much is a sword?"), TEXT("How much are your swords?"), true },
		{ TEXT("What do you do?"), TEXT("what do you do"), true },
		{ TEXT("What do you sell?"), TEXT("Who do you sell to?"), false },
		{ TEXT("What do you sell?"), TEXT("What do you do?"), false },
		{ TEXT("Who are you?"), TEXT("How are you?"), false },
		{ TEXT("How much is a sword?"), TEXT("How much is an axe?"), false },
		{ TEXT("What happened at the old mine?"), TEXT("Who owns the old mine?"), false },
	};
	for (const FPair& Pair : Pairs)
	{
		FNPCAttemptTracker Tracker;
		Tracker.RegisterAttempt(Pair.A);
		TestEqual(FString::Printf(TEXT("'%s' then '%s'"), Pair.A, Pair.B), Tracker.RegisterAttempt(Pair.B), Pair.bSame ? 2 : 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNPCAttemptCountingTest, "NonScriptedDialog.AttemptTracker.Counting", TestFlags)
bool FNPCAttemptCountingTest::RunTest(const FString& Parameters)
{
	FNPCAttemptTracker Tracker;
	const FString Question = TEXT("What do you sell?");
	TestEqual(TEXT("First time"), Tracker.RegisterAttempt(Question), 1);
	TestEqual(TEXT("Second time"), Tracker.RegisterAttempt(Question), 2);
	TestEqual(TEXT("Other question starts at 1"), Tracker.RegisterAttempt(TEXT("Who is the mayor?")), 1);
	TestEqual(TEXT("Count survives other questions"), Tracker.RegisterAttempt(Question), 3);

	Tracker.UndoLastAttempt();
	TestEqual(TEXT("Undo takes one attempt back"), Tracker.GetAttemptCount(Question), 2);

	for (const TCHAR* Line : { TEXT("Hello"), TEXT("Hello"), TEXT("Thank you"), TEXT("yes"), TEXT("?!"), TEXT("what?"), TEXT("why?") })
	{
		TestEqual(FString::Printf(TEXT("'%s' is not counted"), Line), Tracker.RegisterAttempt(Line), 0);
	}

	TestTrue(TEXT("No note on the first attempt"), FNPCAttemptTracker::BuildPromptNote(1, TEXT("Bjorn"), TEXT("gruff")).IsEmpty());
	TestFalse(TEXT("Note on the second attempt"), FNPCAttemptTracker::BuildPromptNote(2, TEXT("Bjorn"), TEXT("gruff")).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNPCPromptHistoryTest, "NonScriptedDialog.AttemptTracker.PromptHistory", TestFlags)
bool FNPCPromptHistoryTest::RunTest(const FString& Parameters)
{
	TArray<FNPCConversationEntry> History;
	auto AddRound = [&History](const TCHAR* Question, const TCHAR* Reply)
	{
		History.Add({ ENPCDialogSpeaker::Player, Question });
		History.Add({ ENPCDialogSpeaker::NPC, Reply });
	};
	AddRound(TEXT("What do you sell?"), TEXT("Swords."));      // 0, 1
	AddRound(TEXT("Who is the mayor?"), TEXT("Old Harald."));  // 2, 3
	AddRound(TEXT("What do you sell?"), TEXT("Told you."));    // 4, 5
	AddRound(TEXT("What do you sell?"), TEXT("Stop it."));     // 6, 7
	History.Add({ ENPCDialogSpeaker::Player, TEXT("What do you sell?") }); // 8

	TestEqual(TEXT("Everything is sent when it fits"), UNPCDialogSubsystem::SelectHistoryForPrompt(History, 4000).Num(), 9);
	TestTrue(TEXT("Only the first round of a repeated question is sent, right before the repeat"),
		UNPCDialogSubsystem::SelectHistoryForPrompt(History, 4000, ENPCRepeatVisibility::FirstAtEnd) == TArray<int32>({ 2, 3, 0, 1, 8 }));
	TestTrue(TEXT("No round of a repeated question is sent"),
		UNPCDialogSubsystem::SelectHistoryForPrompt(History, 4000, ENPCRepeatVisibility::None) == TArray<int32>({ 2, 3, 8 }));
	TestTrue(TEXT("The last line is sent even without room"), UNPCDialogSubsystem::SelectHistoryForPrompt(History, 0) == TArray<int32>({ 8 }));
	TestTrue(TEXT("The oldest lines are left out first"), UNPCDialogSubsystem::SelectHistoryForPrompt(History, 30) == TArray<int32>({ 7, 8 }));
	TestEqual(TEXT("Nothing to send"), UNPCDialogSubsystem::SelectHistoryForPrompt({}, 4000).Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNPCAttemptSavingTest, "NonScriptedDialog.AttemptTracker.Saving", TestFlags)
bool FNPCAttemptSavingTest::RunTest(const FString& Parameters)
{
	UNPCDialogSubsystem* Subsystem = NewObject<UNPCDialogSubsystem>(NewObject<UGameInstance>(GEngine));
	const FName Id(TEXT("AutomationTest_AttemptSaving"));
	const FString Path = Subsystem->GetHistoryFilePath(Id);

	FNPCConversationState Saved;
	Saved.ConversationHistory.Add({ ENPCDialogSpeaker::Player, TEXT("What do you sell?") });
	Saved.AttemptTracker.RegisterAttempt(TEXT("What do you sell?"));
	Saved.AttemptTracker.RegisterAttempt(TEXT("What do you sell?"));
	Subsystem->SaveHistoryToDisk(Id, Saved);

	FNPCConversationState Loaded;
	TestTrue(TEXT("Loads"), Subsystem->LoadHistoryFromDisk(Id, Loaded));
	TestEqual(TEXT("History restored"), Loaded.ConversationHistory.Num(), 1);
	TestEqual(TEXT("Counting continues after loading"), Loaded.AttemptTracker.RegisterAttempt(TEXT("What do you sell?")), 3);

	// Files saved before the counter existed are a bare array of lines.
	FFileHelper::SaveStringToFile(TEXT("[{\"speaker\":\"Player\",\"text\":\"hello\"},{\"speaker\":\"NPC\",\"text\":\"Hi.\"}]"), *Path);
	FNPCConversationState Old;
	TestTrue(TEXT("Old save file loads"), Subsystem->LoadHistoryFromDisk(Id, Old));
	TestEqual(TEXT("Old history restored"), Old.ConversationHistory.Num(), 2);
	TestEqual(TEXT("Old file has no attempts"), Old.AttemptTracker.Attempts.Num(), 0);

	IFileManager::Get().Delete(*Path);
	return true;
}

#endif
