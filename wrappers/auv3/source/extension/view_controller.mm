#import <CoreAudioKit/AUViewController.h>

#import "TargetPlatforms.h"

#import "audio_unit.h"

#include "view.hpp"
#include <tiny_plugin.hpp>

#if !__has_feature(objc_arc)
static_assert(false, "ARC must be enabled for this file");
#endif

@interface Auv3_AUViewController : AUViewController <AUAudioUnitFactory>
@property (nonatomic, retain) AUAudioUnit* audioUnit;

// Use this to attach an externally-created AU (e.g. one already wrapped in
// an AVAudioUnit and inserted in an AVAudioEngine). Handles the same editor +
// parameter-tree wiring that createAudioUnitWithComponentDescription: does.
- (void)bindToAudioUnit:(AUAudioUnit *)au;
@end

@implementation Auv3_AUViewController {
    std::unique_ptr<tiny::auv3::View> _view_adapter;
    std::shared_ptr<tiny::User_editor> _editor;
}

// TODO: - Get this into the plist for AUM.
- (CGSize)preferredContentSize {
    // The session's size, or the default (the user's, else the editor's preferred) before one is bound.
    if ([self.audioUnit isKindOfClass:[Auv3_AUAudioUnit class]]) {
        const auto size = [(Auv3_AUAudioUnit*)self.audioUnit editStore]->size();
        return CGSizeMake(size.w, size.h);
    }
    const auto size = tiny::sizing_of<tiny::User_editor>().preferred;
    return CGSizeMake(size.w, size.h);
}

- (AUAudioUnit*)createAudioUnitWithComponentDescription:(AudioComponentDescription) desc error:(NSError **)error {
    AUAudioUnit *au = [[Auv3_AUAudioUnit alloc] initWithComponentDescription:desc error:error];
    if (!au) return nil;
    [self bindToAudioUnit:au];
    return au;
}

- (void)bindToAudioUnit:(AUAudioUnit *)au {
    if (!au) return;
    self.audioUnit = au;

    Auv3_AUAudioUnit* auv3 = (Auv3_AUAudioUnit*)au;
    [auv3 setupParameterTree];
    if (!_editor) {
        _editor = std::make_shared<tiny::User_editor>(tiny::edit::Context{
            .params = [auv3 actions]->actor(),
            .format = tiny::Format::Auv3,
            .state_adapter = [auv3 stateAdapter]->actor(),
            .undo_redo = [auv3 undoHistory]->actor(),
            .tasks = [auv3 tasks]->actor(), // The AU owns it: the editor lives there too.
            .view = [auv3 editStore]->handle(),
            .size = [auv3 editStore]->size_handle(),
#if TINY_HAS_STATE
            .state = [auv3 stateActor],
#endif
#if TINY_HAS_NOTES_IN
            .notes = [auv3 noteSender],
#endif
        });
    }
    [auv3 setEditor:_editor];
#if TINY_HAS_WORKER
    [auv3 bindEditorToWorker];
#endif

    dispatch_async(dispatch_get_main_queue(), ^{
        [self setupViewAdapter];
    });
}

// main thread
- (void)setupViewAdapter {
    if (!self.audioUnit) return;
    if (!_view_adapter) {
        Auv3_AUAudioUnit* auv3 = (Auv3_AUAudioUnit*)self.audioUnit;
        auto receiver = [auv3 makeReceiver];
#if TINY_HAS_WORKER
        Auv3_AUAudioUnit* __weak weak_auv3 = auv3;
        _view_adapter = std::make_unique<tiny::auv3::View>(tiny::auv3::View::Deps{
            _editor.get(),
            receiver,
            [auv3 tasks],
            [auv3 undoHistory],
            [auv3 actions],
            [weak_auv3]() { [weak_auv3 drainWorkerToEditor]; }
        });
#else
        _view_adapter = std::make_unique<tiny::auv3::View>(tiny::auv3::View::Deps{
            _editor.get(),
            receiver,
            [auv3 tasks],
            [auv3 undoHistory],
            [auv3 actions],
        });
#endif
        auto* custom_view = (__bridge PlatformView*)_view_adapter->create_view(); // also on_create
        [self.view addSubview:custom_view];
        const auto size = self.view.bounds.size;
        _view_adapter->on_resize(static_cast<int32_t>(size.width), static_cast<int32_t>(size.height));
    }
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setupViewAdapter]; //
}


#if TARGET_OS_IOS
- (void)viewWillLayoutSubviews {
    [super viewWillLayoutSubviews];
    if (!_view_adapter) return;
    const auto size = self.view.bounds.size;
    _view_adapter->on_resize(static_cast<int32_t>(size.width), static_cast<int32_t>(size.height)); // Also requests a redraw.
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    if (!_view_adapter) return;
    _view_adapter->on_show();
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    if (!_view_adapter) return;
    _view_adapter->on_hide();
}
#elif TARGET_OS_OSX
- (void)viewWillLayout {
    [super viewWillLayout];
    if (!_view_adapter) return;
    const auto size = self.view.bounds.size;
    _view_adapter->on_resize(static_cast<int32_t>(size.width), static_cast<int32_t>(size.height)); // Also requests a redraw.
}

- (void)viewWillAppear {
    [super viewWillAppear];
    if (!_view_adapter) return;
    _view_adapter->on_show();
}

- (void)viewWillDisappear {
    [super viewWillDisappear];
    if (!_view_adapter) return;
    _view_adapter->on_hide();
}

#endif

- (void)dealloc {
    if (!_view_adapter) return;
    _view_adapter->on_destroy();
    _view_adapter = nullptr;
    //[super dealloc];
}
@end
